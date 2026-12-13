/*
 * pc-test-client: small Wayland clients for testing portals-compositor.
 *
 *   pc-test-client window [--title T] [--size WxH] [--color RRGGBB] [--csd]
 *       an xdg-shell window; asks for server-side decorations unless --csd.
 *       Prints "configure W H STATES" on every configure and "closed" when
 *       the compositor asks it to close (then exits 0).
 *   pc-test-client panel [--height H] [--color RRGGBB]
 *       a layer-shell bar anchored to the bottom with an exclusive zone (a
 *       stand-in for the Portals taskbar).
 *   pc-test-client toplevels list | activate|minimize|unminimize|maximize|
 *       unmaximize|close TITLE
 *       the taskbar's window list (wlr-foreign-toplevel-management).
 *   pc-test-client shot FILE.png [--probe X,Y]...
 *       a screenshot of the first screen (wlr-screencopy); --probe prints the
 *       colour at X,Y.
 *   pc-test-client window ... --inhibit-shortcuts | --lock-pointer | --confine-pointer
 *       also asks for keyboard-shortcuts-inhibit / a pointer lock or confinement;
 *       prints "inhibit active", "pointer locked", "relative DX DY", "motion X Y";
 *       --inhibit-idle keeps the screen on (idle-inhibit, like a video player).
 *   pc-test-client lock [--color RRGGBB] [--unlock-after-ms N]
 *       a minimal ext-session-lock client: prints "locked" (or "finished").
 *   pc-test-client idle --timeout-ms N
 *       ext-idle-notify: prints "idled MS" / "resumed MS" (ms since start).
 *   pc-test-client gamma
 *       wlr-gamma-control: sets a warm ramp; prints "accepted SIZE" or "failed".
 *   pc-test-client vpointer DX DY [--steps N]
 *       moves the pointer by DX,DY through wlr-virtual-pointer.
 *   pc-test-client vkbd type TEXT | key COMBO
 *       types through virtual-keyboard-v1 (US layout), e.g. key super+d.
 */
#define _GNU_SOURCE
#include <cairo.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "ext-idle-notify-v1-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include <time.h>
#include <xkbcommon/xkbcommon.h>

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_output *output;
static struct xdg_wm_base *wm_base;
static struct zxdg_decoration_manager_v1 *deco_mgr;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_foreign_toplevel_manager_v1 *ftl_mgr;
static struct zwlr_screencopy_manager_v1 *screencopy;
static struct ext_session_lock_manager_v1 *lock_mgr;
static struct ext_idle_notifier_v1 *idle_notifier;
static struct zwlr_gamma_control_manager_v1 *gamma_mgr;
static struct zwlr_virtual_pointer_manager_v1 *vptr_mgr;
static struct zwp_virtual_keyboard_manager_v1 *vkbd_mgr;
static struct zwp_pointer_constraints_v1 *constraints;
static struct zwp_relative_pointer_manager_v1 *relptr_mgr;
static struct zwp_keyboard_shortcuts_inhibit_manager_v1 *kbd_inhibit_mgr;
static struct zwp_idle_inhibit_manager_v1 *idle_inhibit_mgr;
static struct wl_output *outputs[8];
static int n_outputs;
static bool running = true;

static void wm_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
	xdg_wm_base_pong(b, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void ftl_bind(struct wl_registry *reg, uint32_t name, uint32_t version);

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
		const char *iface, uint32_t version)
{
	if (!strcmp(iface, wl_compositor_interface.name)) {
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
	} else if (!strcmp(iface, wl_output_interface.name)) {
		struct wl_output *o = wl_registry_bind(reg, name, &wl_output_interface, 1);
		if (!output) {
			output = o;
		}
		if (n_outputs < 8) {
			outputs[n_outputs++] = o;
		}
	} else if (!strcmp(iface, ext_session_lock_manager_v1_interface.name)) {
		lock_mgr = wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
	} else if (!strcmp(iface, ext_idle_notifier_v1_interface.name)) {
		idle_notifier = wl_registry_bind(reg, name, &ext_idle_notifier_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_gamma_control_manager_v1_interface.name)) {
		gamma_mgr = wl_registry_bind(reg, name, &zwlr_gamma_control_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name)) {
		vptr_mgr = wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name)) {
		vkbd_mgr = wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwp_pointer_constraints_v1_interface.name)) {
		constraints = wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1);
	} else if (!strcmp(iface, zwp_relative_pointer_manager_v1_interface.name)) {
		relptr_mgr = wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name)) {
		idle_inhibit_mgr = wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name)) {
		kbd_inhibit_mgr = wl_registry_bind(reg, name,
			&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
	} else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 2);
		xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
	} else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
		deco_mgr = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
		layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
	} else if (!strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name)) {
		ftl_bind(reg, name, version);
	} else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
		screencopy = wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, 1);
	}
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

/* ------------------------------------------------------------ shm buffers */

struct buffer {
	struct wl_buffer *wl;
	void *data;
	int w, h, stride;
	size_t size;
};

static bool buffer_create(struct buffer *b, int w, int h, uint32_t format, int stride)
{
	b->w = w;
	b->h = h;
	b->stride = stride ? stride : w * 4;
	b->size = (size_t)b->stride * h;
	int fd = memfd_create("pc-test", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, b->size) < 0) {
		return false;
	}
	b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b->data == MAP_FAILED) {
		close(fd);
		return false;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, b->size);
	b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, b->stride, format);
	wl_shm_pool_destroy(pool);
	close(fd);
	return true;
}

static void buffer_destroy(struct buffer *b)
{
	if (b->wl) {
		wl_buffer_destroy(b->wl);
		munmap(b->data, b->size);
		b->wl = NULL;
	}
}

static uint32_t parse_color(const char *s)
{
	if (*s == '#') {
		s++;
	}
	return 0xff000000u | (uint32_t)strtoul(s, NULL, 16);
}

/* A window body: the colour, a lighter band at the top (like an app's
 * toolbar) so screenshots show where the client starts. */
static void paint(struct buffer *b, uint32_t color, bool panel)
{
	uint32_t *px = b->data;
	uint32_t light = 0xff000000u | (((color >> 16 & 0xff) + 0xff) / 2) << 16 |
		(((color >> 8 & 0xff) + 0xff) / 2) << 8 | (((color & 0xff) + 0xff) / 2);
	for (int y = 0; y < b->h; y++) {
		for (int x = 0; x < b->w; x++) {
			uint32_t c = color;
			if (!panel && y < 36) {
				c = light;
			}
			if (panel && x >= b->w / 2 - 20 && x < b->w / 2 + 20 && y >= 6 && y < b->h - 6) {
				c = 0xffe8731a; /* a "Start button" */
			}
			px[y * (b->stride / 4) + x] = c;
		}
	}
}

static void roundtrip_or_die(void)
{
	if (wl_display_roundtrip(display) < 0) {
		fprintf(stderr, "pc-test-client: connection lost\n");
		exit(1);
	}
}

static void connect_display(void)
{
	display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "pc-test-client: cannot connect to WAYLAND_DISPLAY\n");
		exit(1);
	}
	struct wl_registry *reg = wl_display_get_registry(display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	roundtrip_or_die();
	roundtrip_or_die();
}

/* ----------------------------------------------------------------- window */

struct window {
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	struct buffer buf;
	int want_w, want_h, w, h;
	int pending_w, pending_h;
	uint32_t color;
	char states[128];
};

static void draw_window(struct window *win)
{
	if (!win->buf.wl || win->buf.w != win->w || win->buf.h != win->h) {
		buffer_destroy(&win->buf);
		buffer_create(&win->buf, win->w, win->h, WL_SHM_FORMAT_XRGB8888, 0);
	}
	paint(&win->buf, win->color, false);
	wl_surface_attach(win->surface, win->buf.wl, 0, 0);
	wl_surface_damage(win->surface, 0, 0, win->w, win->h);
	wl_surface_commit(win->surface);
}

static void xdg_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	struct window *win = data;
	xdg_surface_ack_configure(s, serial);
	win->w = win->pending_w > 0 ? win->pending_w : win->want_w;
	win->h = win->pending_h > 0 ? win->pending_h : win->want_h;
	printf("configure %d %d%s\n", win->w, win->h, win->states);
	fflush(stdout);
	draw_window(win);
}

static const struct xdg_surface_listener xdg_surface_listener = { xdg_surface_configure };

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
		struct wl_array *states)
{
	struct window *win = data;
	win->pending_w = w;
	win->pending_h = h;
	win->states[0] = '\0';
	uint32_t *st;
	wl_array_for_each(st, states) {
		const char *name = *st == XDG_TOPLEVEL_STATE_MAXIMIZED ? " maximized" :
			*st == XDG_TOPLEVEL_STATE_ACTIVATED ? " activated" :
			*st == XDG_TOPLEVEL_STATE_FULLSCREEN ? " fullscreen" :
			*st == XDG_TOPLEVEL_STATE_RESIZING ? " resizing" : "";
		strncat(win->states, name, sizeof(win->states) - strlen(win->states) - 1);
	}
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
	printf("closed\n");
	fflush(stdout);
	running = false;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

/* --- window extras: shortcuts inhibit, pointer lock/confine, relative motion */

static void inh_active(void *d, struct zwp_keyboard_shortcuts_inhibitor_v1 *i)
{
	printf("inhibit active\n");
}

static void inh_inactive(void *d, struct zwp_keyboard_shortcuts_inhibitor_v1 *i)
{
	printf("inhibit inactive\n");
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_listener inh_listener = {
	inh_active, inh_inactive,
};

static void lp_locked(void *d, struct zwp_locked_pointer_v1 *p)
{
	printf("pointer locked\n");
}

static void lp_unlocked(void *d, struct zwp_locked_pointer_v1 *p)
{
	printf("pointer unlocked\n");
}

static const struct zwp_locked_pointer_v1_listener lp_listener = { lp_locked, lp_unlocked };

static void cp_confined(void *d, struct zwp_confined_pointer_v1 *p)
{
	printf("pointer confined\n");
}

static void cp_unconfined(void *d, struct zwp_confined_pointer_v1 *p)
{
	printf("pointer unconfined\n");
}

static const struct zwp_confined_pointer_v1_listener cp_listener = { cp_confined, cp_unconfined };

static void rel_motion(void *d, struct zwp_relative_pointer_v1 *p, uint32_t hi, uint32_t lo,
		wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t dxu, wl_fixed_t dyu)
{
	printf("relative %.0f %.0f\n", wl_fixed_to_double(dx), wl_fixed_to_double(dy));
}

static const struct zwp_relative_pointer_v1_listener rel_listener = { rel_motion };

static void wp_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
		wl_fixed_t x, wl_fixed_t y)
{
	printf("enter %.0f %.0f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
}

static void wp_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
	printf("leave\n");
}

static void wp_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	printf("motion %.0f %.0f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
}

static void wp_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state)
{
}

static void wp_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t v)
{
}

static void wp_frame(void *d, struct wl_pointer *p)
{
	fflush(stdout);
}

static void wp_axis_source(void *d, struct wl_pointer *p, uint32_t source)
{
}

static void wp_axis_stop(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
}

static void wp_axis_discrete(void *d, struct wl_pointer *p, uint32_t axis, int32_t discrete)
{
}

static const struct wl_pointer_listener wp_listener = {
	.enter = wp_enter, .leave = wp_leave, .motion = wp_motion, .button = wp_button,
	.axis = wp_axis, .frame = wp_frame, .axis_source = wp_axis_source,
	.axis_stop = wp_axis_stop, .axis_discrete = wp_axis_discrete,
};

static int run_window(int argc, char **argv)
{
	struct window win = { .want_w = 640, .want_h = 400, .color = 0xff6b4a35 };
	const char *title = "Test window";
	bool csd = false, inhibit = false, lock_ptr = false, confine_ptr = false, no_idle = false;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--title") && i + 1 < argc) {
			title = argv[++i];
		} else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
			sscanf(argv[++i], "%dx%d", &win.want_w, &win.want_h);
		} else if (!strcmp(argv[i], "--color") && i + 1 < argc) {
			win.color = parse_color(argv[++i]);
		} else if (!strcmp(argv[i], "--csd")) {
			csd = true;
		} else if (!strcmp(argv[i], "--inhibit-idle")) {
			no_idle = true;
		} else if (!strcmp(argv[i], "--inhibit-shortcuts")) {
			inhibit = true;
		} else if (!strcmp(argv[i], "--lock-pointer")) {
			lock_ptr = true;
		} else if (!strcmp(argv[i], "--confine-pointer")) {
			confine_ptr = true;
		}
	}
	connect_display();
	if (!compositor || !shm || !wm_base) {
		fprintf(stderr, "pc-test-client: compositor lacks xdg-shell\n");
		return 1;
	}
	win.surface = wl_compositor_create_surface(compositor);
	win.xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, win.surface);
	xdg_surface_add_listener(win.xdg_surface, &xdg_surface_listener, &win);
	win.toplevel = xdg_surface_get_toplevel(win.xdg_surface);
	xdg_toplevel_add_listener(win.toplevel, &toplevel_listener, &win);
	xdg_toplevel_set_title(win.toplevel, title);
	xdg_toplevel_set_app_id(win.toplevel, "portals-test");
	if (deco_mgr && !csd) {
		struct zxdg_toplevel_decoration_v1 *d =
			zxdg_decoration_manager_v1_get_toplevel_decoration(deco_mgr, win.toplevel);
		zxdg_toplevel_decoration_v1_set_mode(d,
			ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	wl_surface_commit(win.surface);
	if (no_idle && idle_inhibit_mgr) {
		zwp_idle_inhibit_manager_v1_create_inhibitor(idle_inhibit_mgr, win.surface);
		printf("idle inhibited\n");
	}
	if (inhibit && kbd_inhibit_mgr && seat) {
		struct zwp_keyboard_shortcuts_inhibitor_v1 *inh =
			zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(kbd_inhibit_mgr,
				win.surface, seat);
		zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inh, &inh_listener, NULL);
	}
	if ((lock_ptr || confine_ptr) && seat) {
		struct wl_pointer *ptr = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(ptr, &wp_listener, NULL);
		if (relptr_mgr) {
			struct zwp_relative_pointer_v1 *rel =
				zwp_relative_pointer_manager_v1_get_relative_pointer(relptr_mgr, ptr);
			zwp_relative_pointer_v1_add_listener(rel, &rel_listener, NULL);
		}
		if (lock_ptr && constraints) {
			struct zwp_locked_pointer_v1 *lp = zwp_pointer_constraints_v1_lock_pointer(
				constraints, win.surface, ptr, NULL,
				ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
			zwp_locked_pointer_v1_add_listener(lp, &lp_listener, NULL);
		} else if (confine_ptr && constraints) {
			struct zwp_confined_pointer_v1 *cp = zwp_pointer_constraints_v1_confine_pointer(
				constraints, win.surface, ptr, NULL,
				ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
			zwp_confined_pointer_v1_add_listener(cp, &cp_listener, NULL);
		}
	}
	while (running && wl_display_dispatch(display) != -1) {
	}
	return 0;
}

/* ------------------------------------------------------------------ panel */

struct panel {
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	struct buffer buf;
	uint32_t color;
};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial,
		uint32_t w, uint32_t h)
{
	struct panel *p = data;
	zwlr_layer_surface_v1_ack_configure(l, serial);
	printf("configure %u %u\n", w, h);
	fflush(stdout);
	buffer_destroy(&p->buf);
	buffer_create(&p->buf, w, h, WL_SHM_FORMAT_XRGB8888, 0);
	paint(&p->buf, p->color, true);
	wl_surface_attach(p->surface, p->buf.wl, 0, 0);
	wl_surface_damage(p->surface, 0, 0, w, h);
	wl_surface_commit(p->surface);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l)
{
	running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static int run_panel(int argc, char **argv)
{
	struct panel p = { .color = 0xff2b1d14 };
	int height = 48;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--height") && i + 1 < argc) {
			height = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--color") && i + 1 < argc) {
			p.color = parse_color(argv[++i]);
		}
	}
	connect_display();
	if (!layer_shell) {
		fprintf(stderr, "pc-test-client: compositor lacks wlr-layer-shell\n");
		return 1;
	}
	p.surface = wl_compositor_create_surface(compositor);
	p.layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, p.surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_TOP, "portals-test-panel");
	zwlr_layer_surface_v1_add_listener(p.layer, &layer_listener, &p);
	zwlr_layer_surface_v1_set_anchor(p.layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_size(p.layer, 0, height);
	zwlr_layer_surface_v1_set_exclusive_zone(p.layer, height);
	wl_surface_commit(p.surface);
	while (running && wl_display_dispatch(display) != -1) {
	}
	return 0;
}

/* -------------------------------------------------------------- toplevels */

struct toplevel {
	struct zwlr_foreign_toplevel_handle_v1 *handle;
	char title[256], app_id[128];
	bool activated, minimized, maximized, fullscreen, closed;
	struct toplevel *next;
};
static struct toplevel *toplevels;

static void tl_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *t)
{
	struct toplevel *tl = data;
	snprintf(tl->title, sizeof(tl->title), "%s", t);
}

static void tl_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *a)
{
	struct toplevel *tl = data;
	snprintf(tl->app_id, sizeof(tl->app_id), "%s", a);
}

static void tl_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
		struct wl_output *o)
{
}

static void tl_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
		struct wl_output *o)
{
}

static void tl_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
		struct wl_array *state)
{
	struct toplevel *tl = data;
	tl->activated = tl->minimized = tl->maximized = tl->fullscreen = false;
	uint32_t *s;
	wl_array_for_each(s, state) {
		switch (*s) {
		case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED: tl->activated = true; break;
		case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED: tl->minimized = true; break;
		case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED: tl->maximized = true; break;
		case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN: tl->fullscreen = true; break;
		}
	}
}

static void tl_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
}

static void tl_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
	struct toplevel *tl = data;
	tl->closed = true;
}

static void tl_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
		struct zwlr_foreign_toplevel_handle_v1 *parent)
{
}

static const struct zwlr_foreign_toplevel_handle_v1_listener tl_listener = {
	.title = tl_title, .app_id = tl_app_id, .output_enter = tl_output_enter,
	.output_leave = tl_output_leave, .state = tl_state, .done = tl_done,
	.closed = tl_closed, .parent = tl_parent,
};

static void mgr_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
		struct zwlr_foreign_toplevel_handle_v1 *h)
{
	struct toplevel *tl = calloc(1, sizeof(*tl));
	tl->handle = h;
	tl->next = toplevels;
	toplevels = tl;
	zwlr_foreign_toplevel_handle_v1_add_listener(h, &tl_listener, tl);
}

static void mgr_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m)
{
}

static const struct zwlr_foreign_toplevel_manager_v1_listener mgr_listener = {
	.toplevel = mgr_toplevel, .finished = mgr_finished,
};

static void ftl_bind(struct wl_registry *reg, uint32_t name, uint32_t version)
{
	ftl_mgr = wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface,
		version < 3 ? version : 3);
	zwlr_foreign_toplevel_manager_v1_add_listener(ftl_mgr, &mgr_listener, NULL);
}

static void print_toplevels(void)
{
	/* the list is newest first; print oldest first */
	struct toplevel *all[256];
	int n = 0;
	for (struct toplevel *t = toplevels; t && n < 256; t = t->next) {
		if (!t->closed) {
			all[n++] = t;
		}
	}
	for (int i = n - 1; i >= 0; i--) {
		struct toplevel *t = all[i];
		printf("title=%s\tapp_id=%s\tactivated=%d\tminimized=%d\tmaximized=%d\tfullscreen=%d\n",
			t->title, t->app_id, t->activated, t->minimized, t->maximized, t->fullscreen);
	}
}

static int run_toplevels(int argc, char **argv)
{
	connect_display();
	if (!ftl_mgr) {
		fprintf(stderr, "pc-test-client: compositor lacks wlr-foreign-toplevel-management\n");
		return 1;
	}
	roundtrip_or_die();
	if (argc < 1 || !strcmp(argv[0], "list")) {
		print_toplevels();
		return 0;
	}
	if (argc < 2) {
		fprintf(stderr, "pc-test-client toplevels ACTION TITLE\n");
		return 2;
	}
	struct toplevel *t = toplevels;
	while (t && (t->closed || strcmp(t->title, argv[1]))) {
		t = t->next;
	}
	if (!t) {
		fprintf(stderr, "pc-test-client: no window titled '%s'\n", argv[1]);
		return 1;
	}
	const char *a = argv[0];
	if (!strcmp(a, "activate")) {
		zwlr_foreign_toplevel_handle_v1_activate(t->handle, seat);
	} else if (!strcmp(a, "minimize")) {
		zwlr_foreign_toplevel_handle_v1_set_minimized(t->handle);
	} else if (!strcmp(a, "unminimize")) {
		zwlr_foreign_toplevel_handle_v1_unset_minimized(t->handle);
	} else if (!strcmp(a, "maximize")) {
		zwlr_foreign_toplevel_handle_v1_set_maximized(t->handle);
	} else if (!strcmp(a, "unmaximize")) {
		zwlr_foreign_toplevel_handle_v1_unset_maximized(t->handle);
	} else if (!strcmp(a, "close")) {
		zwlr_foreign_toplevel_handle_v1_close(t->handle);
	} else {
		fprintf(stderr, "pc-test-client: unknown action %s\n", a);
		return 2;
	}
	roundtrip_or_die();
	roundtrip_or_die();
	print_toplevels();
	return 0;
}

/* ------------------------------------------------------------- screenshot */

struct shot {
	struct buffer buf;
	uint32_t format;
	bool done, failed, y_invert;
};

static void sc_buffer(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t format,
		uint32_t w, uint32_t h, uint32_t stride)
{
	struct shot *s = data;
	s->format = format;
	if (!buffer_create(&s->buf, w, h, format, stride)) {
		s->failed = true;
		return;
	}
	zwlr_screencopy_frame_v1_copy(f, s->buf.wl);
}

static void sc_flags(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t flags)
{
	struct shot *s = data;
	s->y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}

static void sc_ready(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t hi,
		uint32_t lo, uint32_t ns)
{
	struct shot *s = data;
	s->done = true;
}

static void sc_failed(void *data, struct zwlr_screencopy_frame_v1 *f)
{
	struct shot *s = data;
	s->failed = true;
}

static const struct zwlr_screencopy_frame_v1_listener sc_listener = {
	.buffer = sc_buffer, .flags = sc_flags, .ready = sc_ready, .failed = sc_failed,
};

static int run_shot(int argc, char **argv)
{
	if (argc < 1) {
		fprintf(stderr, "pc-test-client shot FILE.png [--probe X,Y]...\n");
		return 2;
	}
	connect_display();
	if (!screencopy || !output) {
		fprintf(stderr, "pc-test-client: compositor lacks wlr-screencopy\n");
		return 1;
	}
	struct shot s = { 0 };
	struct zwlr_screencopy_frame_v1 *f =
		zwlr_screencopy_manager_v1_capture_output(screencopy, 0, output);
	zwlr_screencopy_frame_v1_add_listener(f, &sc_listener, &s);
	while (!s.done && !s.failed && wl_display_dispatch(display) != -1) {
	}
	if (s.failed || !s.done) {
		fprintf(stderr, "pc-test-client: screencopy failed\n");
		return 1;
	}
	if (s.format != WL_SHM_FORMAT_XRGB8888 && s.format != WL_SHM_FORMAT_ARGB8888) {
		fprintf(stderr, "pc-test-client: unexpected format %u\n", s.format);
		return 1;
	}
	/* to a cairo image (same byte order as XRGB8888) */
	cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_RGB24, s.buf.w, s.buf.h);
	unsigned char *dst = cairo_image_surface_get_data(img);
	int dstride = cairo_image_surface_get_stride(img);
	for (int y = 0; y < s.buf.h; y++) {
		int sy = s.y_invert ? s.buf.h - 1 - y : y;
		memcpy(dst + y * dstride, (char *)s.buf.data + sy * s.buf.stride, s.buf.w * 4);
	}
	cairo_surface_mark_dirty(img);
	if (cairo_surface_write_to_png(img, argv[0]) != CAIRO_STATUS_SUCCESS) {
		fprintf(stderr, "pc-test-client: cannot write %s\n", argv[0]);
		return 1;
	}
	for (int i = 1; i + 1 < argc; i++) {
		int x, y;
		if (!strcmp(argv[i], "--probe") && sscanf(argv[i + 1], "%d,%d", &x, &y) == 2 &&
				x >= 0 && y >= 0 && x < s.buf.w && y < s.buf.h) {
			uint32_t p = ((uint32_t *)(dst + y * dstride))[x];
			printf("probe %d,%d #%06X\n", x, y, p & 0xffffff);
			i++;
		}
	}
	printf("shot %dx%d %s\n", s.buf.w, s.buf.h, argv[0]);
	cairo_surface_destroy(img);
	return 0;
}


/* ------------------------------------------------------------------- lock */

struct lock_out {
	struct wl_surface *surface;
	struct ext_session_lock_surface_v1 *ls;
	struct buffer buf;
};
static uint32_t lock_color = 0xff3a2a20;
static bool lock_locked, lock_finished;

static void ls_configure(void *data, struct ext_session_lock_surface_v1 *ls, uint32_t serial,
		uint32_t w, uint32_t h)
{
	struct lock_out *o = data;
	ext_session_lock_surface_v1_ack_configure(ls, serial);
	buffer_destroy(&o->buf);
	buffer_create(&o->buf, w, h, WL_SHM_FORMAT_XRGB8888, 0);
	uint32_t *px = o->buf.data;
	for (uint32_t i = 0; i < w * h; i++) {
		px[i] = lock_color;
	}
	wl_surface_attach(o->surface, o->buf.wl, 0, 0);
	wl_surface_damage(o->surface, 0, 0, w, h);
	wl_surface_commit(o->surface);
}

static const struct ext_session_lock_surface_v1_listener ls_listener = { ls_configure };

static void lk_locked(void *d, struct ext_session_lock_v1 *l)
{
	lock_locked = true;
	printf("locked\n");
}

static void lk_finished(void *d, struct ext_session_lock_v1 *l)
{
	lock_finished = true;
	printf("finished\n");
	running = false;
}

static const struct ext_session_lock_v1_listener lk_listener = { lk_locked, lk_finished };

static long ms_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static int run_lock(int argc, char **argv)
{
	long unlock_after = -1;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--color") && i + 1 < argc) {
			lock_color = parse_color(argv[++i]);
		} else if (!strcmp(argv[i], "--unlock-after-ms") && i + 1 < argc) {
			unlock_after = atol(argv[++i]);
		}
	}
	connect_display();
	if (!lock_mgr) {
		fprintf(stderr, "pc-test-client: compositor lacks ext-session-lock\n");
		return 1;
	}
	struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(lock_mgr);
	ext_session_lock_v1_add_listener(lock, &lk_listener, NULL);
	struct lock_out outs[8] = { 0 };
	for (int i = 0; i < n_outputs; i++) {
		outs[i].surface = wl_compositor_create_surface(compositor);
		outs[i].ls = ext_session_lock_v1_get_lock_surface(lock, outs[i].surface, outputs[i]);
		ext_session_lock_surface_v1_add_listener(outs[i].ls, &ls_listener, &outs[i]);
	}
	long start = ms_now();
	while (running) {
		wl_display_flush(display);
		if (unlock_after >= 0 && lock_locked && ms_now() - start >= unlock_after) {
			ext_session_lock_v1_unlock_and_destroy(lock);
			roundtrip_or_die();
			printf("unlocked\n");
			return 0;
		}
		struct pollfd pfd = { wl_display_get_fd(display), POLLIN, 0 };
		if (wl_display_prepare_read(display) != 0) {
			wl_display_dispatch_pending(display);
			continue;
		}
		if (poll(&pfd, 1, 50) > 0) {
			wl_display_read_events(display);
		} else {
			wl_display_cancel_read(display);
		}
		if (wl_display_dispatch_pending(display) < 0) {
			return 1;
		}
	}
	return lock_finished ? 3 : 0;
}

/* ------------------------------------------------------------------- idle */

static long idle_start;

static void idle_idled(void *d, struct ext_idle_notification_v1 *n)
{
	printf("idled %ld\n", ms_now() - idle_start);
}

static void idle_resumed(void *d, struct ext_idle_notification_v1 *n)
{
	printf("resumed %ld\n", ms_now() - idle_start);
}

static const struct ext_idle_notification_v1_listener idle_listener = {
	idle_idled, idle_resumed,
};

static int run_idle(int argc, char **argv)
{
	uint32_t timeout = 1000;
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--timeout-ms") && i + 1 < argc) {
			timeout = atoi(argv[++i]);
		}
	}
	connect_display();
	if (!idle_notifier || !seat) {
		fprintf(stderr, "pc-test-client: compositor lacks ext-idle-notify\n");
		return 1;
	}
	idle_start = ms_now();
	struct ext_idle_notification_v1 *n =
		ext_idle_notifier_v1_get_idle_notification(idle_notifier, timeout, seat);
	ext_idle_notification_v1_add_listener(n, &idle_listener, NULL);
	printf("watching %u\n", timeout);
	while (running && wl_display_dispatch(display) != -1) {
	}
	return 0;
}

/* ------------------------------------------------------------------ gamma */

static int gamma_size = -1;
static bool gamma_failed;

static void gc_size(void *d, struct zwlr_gamma_control_v1 *g, uint32_t size)
{
	gamma_size = size;
}

static void gc_failed(void *d, struct zwlr_gamma_control_v1 *g)
{
	gamma_failed = true;
}

static const struct zwlr_gamma_control_v1_listener gc_listener = { gc_size, gc_failed };

static int run_gamma(int argc, char **argv)
{
	connect_display();
	if (!gamma_mgr || !output) {
		fprintf(stderr, "pc-test-client: compositor lacks wlr-gamma-control\n");
		return 1;
	}
	struct zwlr_gamma_control_v1 *g =
		zwlr_gamma_control_manager_v1_get_gamma_control(gamma_mgr, output);
	zwlr_gamma_control_v1_add_listener(g, &gc_listener, NULL);
	roundtrip_or_die();
	if (gamma_failed || gamma_size <= 0) {
		printf("failed (this screen has no gamma ramps)\n");
		return 0;
	}
	size_t bytes = (size_t)gamma_size * 3 * sizeof(uint16_t);
	int fd = memfd_create("gamma", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, bytes) < 0) {
		return 1;
	}
	uint16_t *r = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	for (int i = 0; i < gamma_size; i++) {
		uint16_t v = (uint16_t)(65535.0 * i / (gamma_size - 1));
		r[i] = v;
		r[gamma_size + i] = v * 0.85;
		r[2 * gamma_size + i] = v * 0.6;
	}
	munmap(r, bytes);
	zwlr_gamma_control_v1_set_gamma(g, fd);
	close(fd);
	roundtrip_or_die();
	roundtrip_or_die();
	printf(gamma_failed ? "failed\n" : "accepted %d\n", gamma_size);
	return 0;
}

/* ----------------------------------------------------- virtual pointer */

static int run_vpointer(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "pc-test-client vpointer DX DY [--steps N]\n");
		return 2;
	}
	double dx = atof(argv[0]), dy = atof(argv[1]);
	int steps = 1;
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--steps") && i + 1 < argc) {
			steps = atoi(argv[++i]);
		}
	}
	connect_display();
	if (!vptr_mgr) {
		fprintf(stderr, "pc-test-client: compositor lacks wlr-virtual-pointer\n");
		return 1;
	}
	struct zwlr_virtual_pointer_v1 *p =
		zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vptr_mgr, seat);
	roundtrip_or_die();
	for (int i = 0; i < steps; i++) {
		zwlr_virtual_pointer_v1_motion(p, (uint32_t)ms_now(), wl_fixed_from_double(dx / steps),
			wl_fixed_from_double(dy / steps));
		zwlr_virtual_pointer_v1_frame(p);
		roundtrip_or_die();
	}
	zwlr_virtual_pointer_v1_destroy(p);
	roundtrip_or_die();
	printf("moved %.0f %.0f\n", dx, dy);
	return 0;
}

/* ---------------------------------------------------- virtual keyboard */

static struct xkb_keymap *vk_map;
static struct zwp_virtual_keyboard_v1 *vk;

static bool find_key(xkb_keysym_t sym, xkb_keycode_t *code, bool *shift)
{
	for (xkb_keycode_t k = xkb_keymap_min_keycode(vk_map); k <= xkb_keymap_max_keycode(vk_map);
			k++) {
		for (int level = 0; level < 2; level++) {
			const xkb_keysym_t *syms;
			int n = xkb_keymap_key_get_syms_by_level(vk_map, k, 0, level, &syms);
			if (n > 0 && syms[0] == sym) {
				*code = k;
				*shift = level == 1;
				return true;
			}
		}
	}
	return false;
}

static uint32_t mod_mask(const char *name)
{
	xkb_mod_index_t i = xkb_keymap_mod_get_index(vk_map, name);
	return i == XKB_MOD_INVALID ? 0 : 1u << i;
}

static void vk_press(xkb_keysym_t sym, uint32_t mods)
{
	xkb_keycode_t code;
	bool shift;
	if (!find_key(sym, &code, &shift)) {
		fprintf(stderr, "pc-test-client: no key for keysym 0x%x\n", sym);
		return;
	}
	uint32_t m = mods | (shift ? mod_mask(XKB_MOD_NAME_SHIFT) : 0);
	uint32_t t = (uint32_t)ms_now();
	if (m) {
		zwp_virtual_keyboard_v1_modifiers(vk, m, 0, 0, 0);
	}
	zwp_virtual_keyboard_v1_key(vk, t, code - 8, WL_KEYBOARD_KEY_STATE_PRESSED);
	zwp_virtual_keyboard_v1_key(vk, t + 1, code - 8, WL_KEYBOARD_KEY_STATE_RELEASED);
	if (m) {
		zwp_virtual_keyboard_v1_modifiers(vk, 0, 0, 0, 0);
	}
	roundtrip_or_die();
}

static int run_vkbd(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "pc-test-client vkbd type TEXT | key COMBO\n");
		return 2;
	}
	connect_display();
	if (!vkbd_mgr || !seat) {
		fprintf(stderr, "pc-test-client: compositor lacks virtual-keyboard\n");
		return 1;
	}
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names names = { .layout = "us" };
	vk_map = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	char *str = xkb_keymap_get_as_string(vk_map, XKB_KEYMAP_FORMAT_TEXT_V1);
	size_t len = strlen(str) + 1;
	int fd = memfd_create("keymap", MFD_CLOEXEC);
	if (fd < 0 || write(fd, str, len) != (ssize_t)len) {
		return 1;
	}
	vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vkbd_mgr, seat);
	zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, len);
	close(fd);
	free(str);
	roundtrip_or_die();
	if (!strcmp(argv[0], "type")) {
		for (const char *p = argv[1]; *p; p++) {
			xkb_keysym_t sym = *p == '\n' ? XKB_KEY_Return : xkb_utf32_to_keysym((unsigned char)*p);
			vk_press(sym, 0);
		}
	} else if (!strcmp(argv[0], "key")) {
		char tmp[128];
		snprintf(tmp, sizeof(tmp), "%s", argv[1]);
		uint32_t mods = 0;
		xkb_keysym_t sym = XKB_KEY_NoSymbol;
		for (char *part = strtok(tmp, "+"); part; part = strtok(NULL, "+")) {
			if (!strcmp(part, "super")) {
				mods |= mod_mask(XKB_MOD_NAME_LOGO);
			} else if (!strcmp(part, "ctrl")) {
				mods |= mod_mask(XKB_MOD_NAME_CTRL);
			} else if (!strcmp(part, "alt")) {
				mods |= mod_mask(XKB_MOD_NAME_ALT);
			} else if (!strcmp(part, "shift")) {
				mods |= mod_mask(XKB_MOD_NAME_SHIFT);
			} else {
				sym = xkb_keysym_from_name(part, XKB_KEYSYM_CASE_INSENSITIVE);
			}
		}
		vk_press(sym, mods);
	}
	zwp_virtual_keyboard_v1_destroy(vk);
	roundtrip_or_die();
	printf("typed\n");
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: pc-test-client window|panel|toplevels|shot ...\n");
		return 2;
	}
	const char *mode = argv[1];
	if (!strcmp(mode, "window")) {
		return run_window(argc - 2, argv + 2);
	} else if (!strcmp(mode, "panel")) {
		return run_panel(argc - 2, argv + 2);
	} else if (!strcmp(mode, "toplevels")) {
		return run_toplevels(argc - 2, argv + 2);
	} else if (!strcmp(mode, "shot")) {
		return run_shot(argc - 2, argv + 2);
	} else if (!strcmp(mode, "lock")) {
		return run_lock(argc - 2, argv + 2);
	} else if (!strcmp(mode, "idle")) {
		return run_idle(argc - 2, argv + 2);
	} else if (!strcmp(mode, "gamma")) {
		return run_gamma(argc - 2, argv + 2);
	} else if (!strcmp(mode, "vpointer")) {
		return run_vpointer(argc - 2, argv + 2);
	} else if (!strcmp(mode, "vkbd")) {
		return run_vkbd(argc - 2, argv + 2);
	}
	fprintf(stderr, "pc-test-client: unknown mode %s\n", mode);
	return 2;
}
