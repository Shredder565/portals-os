/*
 * portals-lock: the Portals lock screen, in the Windows 11 style.
 *
 * First the clock and the date over the wallpaper. A key, a click or a
 * touch shows the user's picture, name and a password box over a blurred
 * wallpaper. Enter checks the password through PAM (service "portals-lock",
 * see auth.c); a wrong one shows "The password is incorrect. Try again."
 * after PAM's delay. Escape, or a minute without input, goes back to the
 * clock.
 *
 * It is a Wayland client of the ext-session-lock-v1 protocol: the
 * compositor (portals-compositor, or any other with that protocol) keeps
 * the session locked until we unlock it, also if we crash.
 *
 *   portals-lock [--wallpaper FILE.png]
 *
 * Drawn with cairo and pango into shared memory, like the compositor's
 * title bars; nothing is drawn unless something changes (once a minute for
 * the clock).
 */
#define _GNU_SOURCE
#include <cairo.h>
#include <errno.h>
#include <glib.h>
#include <locale.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "auth.h"
#include "ext-session-lock-v1-client-protocol.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define IDLE_BACK_MS 60000   /* back to the clock after a minute */
#define MIN_FAIL_MS 1500     /* a wrong password answers no faster than this */

enum view { VIEW_CLOCK, VIEW_PASSWORD, VIEW_CHECKING };

struct output {
	struct wl_list link;
	uint32_t global;
	struct wl_output *wl_output;
	int scale;
	struct wl_surface *surface;
	struct ext_session_lock_surface_v1 *lock_surface;
	int width, height;
	bool configured;
	cairo_surface_t *blur;      /* small copy of the wallpaper, scaled up = blurred */
	int blur_w, blur_h;
};

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct wl_touch *touch;
	struct ext_session_lock_manager_v1 *lock_mgr;
	struct ext_session_lock_v1 *lock;
	struct wl_list outputs;
	bool locked, finished, running;

	struct xkb_context *xkb;
	struct xkb_keymap *keymap;
	struct xkb_state *xkb_state;

	enum view view;
	char password[1024];
	size_t password_len;
	char error[256];
	long last_input_ms;
	long check_started_ms;
	int auth_fd;
	pid_t auth_pid;
	int auth_result;           /* waiting to be shown after MIN_FAIL_MS */
	char auth_message[256];
	int clock_fd, delay_fd;

	char user[256];
	char full_name[256];
	cairo_surface_t *avatar;
	cairo_surface_t *wallpaper;
} L;

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------ drawing */

static void rgb(cairo_t *cr, unsigned hex, double a)
{
	cairo_set_source_rgba(cr, ((hex >> 16) & 0xff) / 255.0, ((hex >> 8) & 0xff) / 255.0,
		(hex & 0xff) / 255.0, a);
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
	cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
	cairo_close_path(cr);
}

/* The Portals autumn scene (the same picture the sign-in screen falls back
 * to): an orange evening sky, the sun, dark hills and pine trees. */
static void draw_scene(cairo_t *cr, double w, double h)
{
	if (L.wallpaper) {
		double iw = cairo_image_surface_get_width(L.wallpaper);
		double ih = cairo_image_surface_get_height(L.wallpaper);
		double s = fmax(w / iw, h / ih);
		cairo_save(cr);
		cairo_translate(cr, (w - iw * s) / 2, (h - ih * s) / 2);
		cairo_scale(cr, s, s);
		cairo_set_source_surface(cr, L.wallpaper, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
		return;
	}
	cairo_pattern_t *sky = cairo_pattern_create_linear(0, 0, 0, h);
	cairo_pattern_add_color_stop_rgb(sky, 0.0, 0x2A / 255.0, 0x19 / 255.0, 0x10 / 255.0);
	cairo_pattern_add_color_stop_rgb(sky, 0.30, 0x5E / 255.0, 0x30 / 255.0, 0x14 / 255.0);
	cairo_pattern_add_color_stop_rgb(sky, 0.62, 0xC5 / 255.0, 0x5C / 255.0, 0x18 / 255.0);
	cairo_pattern_add_color_stop_rgb(sky, 1.0, 0xC5 / 255.0, 0x5C / 255.0, 0x18 / 255.0);
	cairo_set_source(cr, sky);
	cairo_paint(cr);
	cairo_pattern_destroy(sky);

	double sx = 0.729 * w, sy = 0.49 * h, sr = 0.078 * w;
	cairo_pattern_t *sun = cairo_pattern_create_linear(0, sy - sr, 0, sy + sr);
	cairo_pattern_add_color_stop_rgb(sun, 0, 0xD3 / 255.0, 0x93 / 255.0, 0x4B / 255.0);
	cairo_pattern_add_color_stop_rgb(sun, 1, 0xF7 / 255.0, 0xAD / 255.0, 0x57 / 255.0);
	cairo_set_source(cr, sun);
	cairo_arc(cr, sx, sy, sr, 0, 2 * M_PI);
	cairo_fill(cr);
	cairo_pattern_destroy(sun);

	static const double hills[][2] = {
		{ 0, 0.703 }, { 0.208, 0.593 }, { 0.417, 0.667 }, { 0.677, 0.574 }, { 1, 0.686 },
	};
	cairo_move_to(cr, 0, h);
	for (size_t i = 0; i < sizeof(hills) / sizeof(hills[0]); i++) {
		cairo_line_to(cr, hills[i][0] * w, hills[i][1] * h);
	}
	cairo_line_to(cr, w, h);
	cairo_close_path(cr);
	rgb(cr, 0x2D1B11, 1);
	cairo_fill(cr);

	static const double trees[] = { 0.13, 0.17, 0.2, 0.15, 0.18, 0.13, 0.16, 0.2, 0.15,
		0.19, 0.14, 0.17 };
	double base = 0.926 * h, tw = 0.047 * w;
	rgb(cr, 0x22150D, 1);
	for (int i = 0; i < 12; i++) {
		double cx = (0.042 + i * 0.0834) * w;
		cairo_move_to(cr, cx - tw / 2, base);
		cairo_line_to(cr, cx, base - trees[i] * h);
		cairo_line_to(cr, cx + tw / 2, base);
		cairo_close_path(cr);
	}
	cairo_fill(cr);
}

static void ensure_blur(struct output *o)
{
	int bw = o->width / 24 + 2, bh = o->height / 24 + 2;
	if (o->blur && o->blur_w == bw && o->blur_h == bh) {
		return;
	}
	if (o->blur) {
		cairo_surface_destroy(o->blur);
	}
	o->blur = cairo_image_surface_create(CAIRO_FORMAT_RGB24, bw, bh);
	o->blur_w = bw;
	o->blur_h = bh;
	cairo_t *cr = cairo_create(o->blur);
	cairo_scale(cr, (double)bw / o->width, (double)bh / o->height);
	draw_scene(cr, o->width, o->height);
	cairo_destroy(cr);
}

static PangoLayout *text(cairo_t *cr, const char *font, double px, const char *s)
{
	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_from_string(font);
	pango_font_description_set_absolute_size(fd, px * PANGO_SCALE);
	pango_layout_set_font_description(layout, fd);
	pango_font_description_free(fd);
	pango_layout_set_text(layout, s, -1);
	return layout;
}

/* Text centred on cx with its top at y; returns its height. */
static double centred(cairo_t *cr, const char *font, double px, const char *s, double cx,
		double y)
{
	PangoLayout *layout = text(cr, font, px, s);
	int tw, th;
	pango_layout_get_pixel_size(layout, &tw, &th);
	cairo_move_to(cr, cx - tw / 2.0, y);
	pango_cairo_show_layout(cr, layout);
	g_object_unref(layout);
	return th;
}

static void draw_logo(cairo_t *cr)
{
	/* the Portals mark: an orange tile with an arch, then the name */
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 26, 0, 52);
	cairo_pattern_add_color_stop_rgb(g, 0, 0xF0 / 255.0, 0x8A / 255.0, 0x2E / 255.0);
	cairo_pattern_add_color_stop_rgb(g, 1, 0xD2 / 255.0, 0x5E / 255.0, 0x12 / 255.0);
	cairo_set_source(cr, g);
	rounded_rect(cr, 29, 25, 26, 26, 6);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	rgb(cr, 0xFFFFFF, 1);
	cairo_set_line_width(cr, 3);
	cairo_move_to(cr, 37, 46);
	cairo_line_to(cr, 37, 37);
	cairo_arc(cr, 42, 37, 5, M_PI, 2 * M_PI);
	cairo_line_to(cr, 47, 46);
	cairo_stroke(cr);
	rgb(cr, 0xF3E6D6, 0.95);
	PangoLayout *l = text(cr, "Noto Sans SemiBold", 15, "Portals");
	int tw, th;
	pango_layout_get_pixel_size(l, &tw, &th);
	cairo_move_to(cr, 66, 38 - th / 2.0);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void draw_clock_view(cairo_t *cr, double w, double h)
{
	draw_scene(cr, w, h);
	draw_logo(cr);
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char clock[16], date[128];
	strftime(clock, sizeof(clock), "%H:%M", &tm);
	strftime(date, sizeof(date), "%A, %B %-d", &tm);
	double big = fmax(48, h * 0.11);
	/* a soft shadow keeps the white text readable on any wallpaper */
	rgb(cr, 0x000000, 0.18);
	centred(cr, "Noto Sans SemiBold", big, clock, w / 2 + 1, h * 0.135 + 2);
	rgb(cr, 0xF6EBDD, 1);
	double ch = centred(cr, "Noto Sans SemiBold", big, clock, w / 2, h * 0.135);
	centred(cr, "Noto Sans Medium", fmax(16, h * 0.026), date, w / 2, h * 0.135 + ch * 0.98);

	rgb(cr, 0xF3E6D6, 0.92);
	double hy = h - 62;
	PangoLayout *l = text(cr, "Noto Sans", 15, "Click, press a key, or swipe up to sign in");
	int tw, th;
	pango_layout_get_pixel_size(l, &tw, &th);
	double x = (w - tw) / 2 + 9;
	cairo_move_to(cr, x, hy);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	cairo_set_line_width(cr, 1.5);
	cairo_move_to(cr, x - 19, hy + 4);
	cairo_line_to(cr, x - 14, hy - 1);
	cairo_line_to(cr, x - 9, hy + 4);
	cairo_stroke(cr);
}

static void draw_avatar(cairo_t *cr, double cx, double cy, double r)
{
	cairo_save(cr);
	cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
	cairo_clip(cr);
	if (L.avatar) {
		double iw = cairo_image_surface_get_width(L.avatar);
		double ih = cairo_image_surface_get_height(L.avatar);
		double s = 2 * r / fmin(iw, ih);
		cairo_translate(cr, cx - iw * s / 2, cy - ih * s / 2);
		cairo_scale(cr, s, s);
		cairo_set_source_surface(cr, L.avatar, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
	} else {
		cairo_pattern_t *g = cairo_pattern_create_linear(0, cy - r, 0, cy + r);
		cairo_pattern_add_color_stop_rgb(g, 0, 0xF2 / 255.0, 0x9C / 255.0, 0x4A / 255.0);
		cairo_pattern_add_color_stop_rgb(g, 1, 0xC6 / 255.0, 0x57 / 255.0, 0x12 / 255.0);
		cairo_set_source(cr, g);
		cairo_paint(cr);
		cairo_pattern_destroy(g);
		/* the first letter of the name */
		char initial[8] = "?";
		const char *name = L.full_name[0] ? L.full_name : L.user;
		if (*name && g_utf8_validate(name, -1, NULL)) {
			gunichar c = g_unichar_toupper(g_utf8_get_char(name));
			int n = g_unichar_to_utf8(c, initial);
			initial[n] = '\0';
		}
		rgb(cr, 0xFFF6EC, 1);
		PangoLayout *l = text(cr, "Noto Sans SemiBold", r * 0.95, initial);
		int tw, th;
		pango_layout_get_pixel_size(l, &tw, &th);
		cairo_move_to(cr, cx - tw / 2.0, cy - th / 2.0);
		pango_cairo_show_layout(cr, l);
		g_object_unref(l);
	}
	cairo_restore(cr);
	cairo_new_path(cr);
	cairo_set_line_width(cr, 2);
	rgb(cr, 0xF5B97A, 0.6);
	cairo_arc(cr, cx, cy, r - 1, 0, 2 * M_PI);
	cairo_stroke(cr);
}

static bool caps_lock(void)
{
	return L.xkb_state && xkb_state_mod_name_is_active(L.xkb_state, XKB_MOD_NAME_CAPS,
		XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void draw_password_view(cairo_t *cr, struct output *o, double w, double h)
{
	ensure_blur(o);
	cairo_save(cr);
	cairo_scale(cr, w / (o->blur_w - 2), h / (o->blur_h - 2));
	cairo_set_source_surface(cr, o->blur, -1, -1);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
	cairo_paint(cr);
	cairo_restore(cr);
	rgb(cr, 0x120A05, 0.22);
	cairo_paint(cr);
	draw_logo(cr);

	double r = fmax(48, h * 0.081);
	double cy = h * 0.38;
	draw_avatar(cr, w / 2, cy, r);
	rgb(cr, 0xF6EBDD, 1);
	const char *name = L.full_name[0] ? L.full_name : L.user;
	double nh = centred(cr, "Noto Sans SemiBold", fmax(20, h * 0.027), name, w / 2,
		cy + r + h * 0.02);

	double bw = 320, bh = 40;
	double bx = (w - bw) / 2, by = cy + r + h * 0.02 + nh + 22;
	if (L.view == VIEW_CHECKING) {
		/* Windows shows a spinner; three dots are enough */
		rgb(cr, 0xF3E6D6, 0.9);
		long phase = (now_ms() / 400) % 3;
		for (int i = 0; i < 3; i++) {
			cairo_arc(cr, w / 2 - 16 + i * 16, by + bh / 2, i == phase ? 4 : 3, 0, 2 * M_PI);
			cairo_fill(cr);
		}
		centred(cr, "Noto Sans", 14, "Welcome", w / 2, by + bh + 8);
		return;
	}
	rgb(cr, 0x2A1910, 0.82);
	rounded_rect(cr, bx, by, bw, bh, 4);
	cairo_fill(cr);
	rgb(cr, 0xFFFFFF, 0.14);
	cairo_set_line_width(cr, 1);
	rounded_rect(cr, bx + 0.5, by + 0.5, bw - 1, bh - 1, 4);
	cairo_stroke(cr);
	rgb(cr, 0xE8731A, 1);
	cairo_rectangle(cr, bx + 1, by + bh - 2, bw - 2, 2);
	cairo_fill(cr);

	/* the text: dots for the typed characters, or the placeholder */
	double tx = bx + 14;
	if (L.password_len == 0) {
		rgb(cr, 0xF3E6D6, 0.55);
		PangoLayout *l = text(cr, "Noto Sans", 15, "Password");
		int tw, th;
		pango_layout_get_pixel_size(l, &tw, &th);
		cairo_move_to(cr, tx, by + (bh - th) / 2);
		pango_cairo_show_layout(cr, l);
		g_object_unref(l);
		rgb(cr, 0xF3E6D6, 0.9);
		cairo_rectangle(cr, tx, by + 11, 1, bh - 22);
		cairo_fill(cr);
	} else {
		long chars = g_utf8_strlen(L.password, L.password_len);
		double dx = 0;
		rgb(cr, 0xF6EBDD, 1);
		for (long i = 0; i < chars && tx + dx < bx + bw - 60; i++, dx += 11) {
			cairo_arc(cr, tx + dx + 4, by + bh / 2, 3.5, 0, 2 * M_PI);
			cairo_fill(cr);
		}
		rgb(cr, 0xF3E6D6, 0.9);
		cairo_rectangle(cr, tx + dx + 2, by + 11, 1, bh - 22);
		cairo_fill(cr);
	}
	/* the arrow button */
	double ax = bx + bw - 36, ay = by + 4;
	rgb(cr, 0xE8731A, 1);
	rounded_rect(cr, ax, ay, 32, 32, 3);
	cairo_fill(cr);
	rgb(cr, 0xFFFFFF, 1);
	cairo_set_line_width(cr, 1.6);
	cairo_move_to(cr, ax + 10, ay + 16);
	cairo_line_to(cr, ax + 22, ay + 16);
	cairo_move_to(cr, ax + 17, ay + 11);
	cairo_line_to(cr, ax + 22, ay + 16);
	cairo_line_to(cr, ax + 17, ay + 21);
	cairo_stroke(cr);

	double my = by + bh + 14;
	if (L.error[0]) {
		rgb(cr, 0xF6EBDD, 1);
		my += centred(cr, "Noto Sans", 14, L.error, w / 2, my) + 6;
	}
	if (caps_lock()) {
		rgb(cr, 0xF3E6D6, 0.85);
		centred(cr, "Noto Sans", 13, "Caps Lock is on", w / 2, my);
	}
}

/* ---------------------------------------------------------- buffers */

struct buffer {
	struct wl_buffer *wl;
	void *data;
	size_t size;
};

static void buffer_release(void *data, struct wl_buffer *wl)
{
	struct buffer *b = data;
	wl_buffer_destroy(b->wl);
	munmap(b->data, b->size);
	free(b);
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void render(struct output *o)
{
	if (!o->configured || o->width <= 0 || o->height <= 0) {
		return;
	}
	int s = o->scale > 0 ? o->scale : 1;
	int pw = o->width * s, ph = o->height * s;
	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, pw);
	struct buffer *b = calloc(1, sizeof(*b));
	b->size = (size_t)stride * ph;
	int fd = memfd_create("portals-lock", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, b->size) < 0) {
		if (fd >= 0) {
			close(fd);
		}
		free(b);
		return;
	}
	b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b->data == MAP_FAILED) {
		close(fd);
		free(b);
		return;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(L.shm, fd, b->size);
	b->wl = wl_shm_pool_create_buffer(pool, 0, pw, ph, stride, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_buffer_add_listener(b->wl, &buffer_listener, b);

	cairo_surface_t *cs = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_RGB24,
		pw, ph, stride);
	cairo_t *cr = cairo_create(cs);
	cairo_scale(cr, s, s);
	if (L.view == VIEW_CLOCK) {
		draw_clock_view(cr, o->width, o->height);
	} else {
		draw_password_view(cr, o, o->width, o->height);
	}
	cairo_destroy(cr);
	cairo_surface_flush(cs);
	cairo_surface_destroy(cs);

	wl_surface_set_buffer_scale(o->surface, s);
	wl_surface_attach(o->surface, b->wl, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, pw, ph);
	wl_surface_commit(o->surface);
}

static void render_all(void)
{
	struct output *o;
	wl_list_for_each(o, &L.outputs, link) {
		render(o);
	}
}

/* ------------------------------------------------------- the password */

static void wipe_password(void)
{
	explicit_bzero(L.password, sizeof(L.password));
	L.password_len = 0;
}

static void show_view(enum view v)
{
	if (v == VIEW_CLOCK) {
		wipe_password();
		L.error[0] = '\0';
	}
	L.view = v;
	render_all();
}

static void submit(void)
{
	if (L.password_len == 0 || L.view != VIEW_PASSWORD) {
		return;
	}
	L.auth_fd = pl_auth_start(L.user, L.password, &L.auth_pid);
	wipe_password();
	if (L.auth_fd < 0) {
		snprintf(L.error, sizeof(L.error), "The password could not be checked.");
		render_all();
		return;
	}
	L.error[0] = '\0';
	L.check_started_ms = now_ms();
	show_view(VIEW_CHECKING);
}

static void show_auth_result(void)
{
	if (L.auth_result == 1) {
		ext_session_lock_v1_unlock_and_destroy(L.lock);
		L.lock = NULL;
		wl_display_roundtrip(L.display);
		L.running = false;
		return;
	}
	if (L.auth_result == 0) {
		snprintf(L.error, sizeof(L.error), "The password is incorrect. Try again.");
	} else {
		snprintf(L.error, sizeof(L.error), "%s",
			L.auth_message[0] ? L.auth_message : "The password could not be checked.");
	}
	L.last_input_ms = now_ms();
	show_view(VIEW_PASSWORD);
}

static void auth_done(void)
{
	L.auth_result = pl_auth_finish(L.auth_fd, L.auth_pid, L.auth_message,
		sizeof(L.auth_message));
	L.auth_fd = -1;
	long wait = MIN_FAIL_MS - (now_ms() - L.check_started_ms);
	if (L.auth_result != 1 && wait > 0) {
		/* a wrong password never answers at once (guessing stays slow) */
		struct itimerspec its = { .it_value = { wait / 1000, (wait % 1000) * 1000000L } };
		timerfd_settime(L.delay_fd, 0, &its, NULL);
		return;
	}
	show_auth_result();
}

static void type_utf8(const char *s)
{
	size_t n = strlen(s);
	if (n == 0 || L.password_len + n >= sizeof(L.password) - 1) {
		return;
	}
	memcpy(L.password + L.password_len, s, n);
	L.password_len += n;
	L.password[L.password_len] = '\0';
}

static void backspace(void)
{
	if (L.password_len == 0) {
		return;
	}
	const char *prev = g_utf8_find_prev_char(L.password, L.password + L.password_len);
	size_t keep = prev ? (size_t)(prev - L.password) : 0;
	explicit_bzero(L.password + keep, L.password_len - keep);
	L.password_len = keep;
}

static void wake(void)
{
	L.last_input_ms = now_ms();
	if (L.view == VIEW_CLOCK) {
		show_view(VIEW_PASSWORD);
	}
}

static void key(xkb_keysym_t sym, const char *utf8, bool ctrl)
{
	L.last_input_ms = now_ms();
	if (L.view == VIEW_CHECKING) {
		return;
	}
	if (L.view == VIEW_CLOCK) {
		show_view(VIEW_PASSWORD);
		if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter ||
				sym == XKB_KEY_space) {
			return;   /* those only wake it up */
		}
	}
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		submit();
		return;
	case XKB_KEY_Escape:
		if (L.password_len) {
			wipe_password();
			render_all();
		} else {
			show_view(VIEW_CLOCK);
		}
		return;
	case XKB_KEY_BackSpace:
		if (ctrl) {
			wipe_password();
		} else {
			backspace();
		}
		break;
	case XKB_KEY_Caps_Lock:
		break;
	default:
		if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
			wipe_password();
		} else if (!ctrl && utf8[0] && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f) {
			type_utf8(utf8);
			L.error[0] = '\0';
		}
		break;
	}
	render_all();
}

/* ---------------------------------------------------------- keyboard */

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int fd,
		uint32_t size)
{
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) {
		return;
	}
	struct xkb_keymap *km = xkb_keymap_new_from_string(L.xkb, map,
		XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km) {
		return;
	}
	xkb_state_unref(L.xkb_state);
	xkb_keymap_unref(L.keymap);
	L.keymap = km;
	L.xkb_state = xkb_state_new(km);
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s, struct wl_array *keys)
{
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s)
{
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
		uint32_t keycode, uint32_t state)
{
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !L.xkb_state) {
		return;
	}
	xkb_keycode_t code = keycode + 8;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(L.xkb_state, code);
	char utf8[16] = "";
	xkb_state_key_get_utf8(L.xkb_state, code, utf8, sizeof(utf8));
	bool ctrl = xkb_state_mod_name_is_active(L.xkb_state, XKB_MOD_NAME_CTRL,
		XKB_STATE_MODS_EFFECTIVE) > 0;
	key(sym, utf8, ctrl);
	explicit_bzero(utf8, sizeof(utf8));
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
	if (!L.xkb_state) {
		return;
	}
	bool caps = caps_lock();
	xkb_state_update_mask(L.xkb_state, depressed, latched, locked, 0, 0, group);
	if (caps != caps_lock() && L.view == VIEW_PASSWORD) {
		render_all();
	}
}

static void kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
}

static const struct wl_keyboard_listener kb_listener = {
	kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat,
};

/* ------------------------------------------------------ pointer, touch */

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
		wl_fixed_t x, wl_fixed_t y)
{
	/* the compositor shows its normal arrow */
}

static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
}

static void ptr_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
}

static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state)
{
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		if (L.view == VIEW_PASSWORD && L.password_len) {
			L.last_input_ms = now_ms();
			return;
		}
		wake();
	}
}

static void ptr_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t v)
{
}

static const struct wl_pointer_listener ptr_listener = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion,
	.button = ptr_button, .axis = ptr_axis,
};

static void touch_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time,
		struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	wake();
}

static void touch_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
}

static void touch_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id,
		wl_fixed_t x, wl_fixed_t y)
{
}

static void touch_frame(void *d, struct wl_touch *t)
{
}

static void touch_cancel(void *d, struct wl_touch *t)
{
}

static const struct wl_touch_listener touch_listener = {
	.down = touch_down, .up = touch_up, .motion = touch_motion,
	.frame = touch_frame, .cancel = touch_cancel,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !L.keyboard) {
		L.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(L.keyboard, &kb_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && L.keyboard) {
		wl_keyboard_release(L.keyboard);
		L.keyboard = NULL;
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !L.pointer) {
		L.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(L.pointer, &ptr_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !L.touch) {
		L.touch = wl_seat_get_touch(seat);
		wl_touch_add_listener(L.touch, &touch_listener, NULL);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
}

static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

/* --------------------------------------------------- outputs, lock */

static void lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *ls,
		uint32_t serial, uint32_t w, uint32_t h)
{
	struct output *o = data;
	ext_session_lock_surface_v1_ack_configure(ls, serial);
	o->width = w;
	o->height = h;
	o->configured = true;
	render(o);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
	lock_surface_configure,
};

static void create_lock_surface(struct output *o)
{
	if (!L.lock || o->surface) {
		return;
	}
	o->surface = wl_compositor_create_surface(L.compositor);
	o->lock_surface = ext_session_lock_v1_get_lock_surface(L.lock, o->surface, o->wl_output);
	ext_session_lock_surface_v1_add_listener(o->lock_surface, &lock_surface_listener, o);
}

static void destroy_output(struct output *o)
{
	if (o->lock_surface) {
		ext_session_lock_surface_v1_destroy(o->lock_surface);
	}
	if (o->surface) {
		wl_surface_destroy(o->surface);
	}
	if (o->blur) {
		cairo_surface_destroy(o->blur);
	}
	wl_output_release(o->wl_output);
	wl_list_remove(&o->link);
	free(o);
}

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
		int32_t ph, int32_t sub, const char *make, const char *model, int32_t transform)
{
}

static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h,
		int32_t refresh)
{
}

static void out_done(void *d, struct wl_output *o)
{
	struct output *out = d;
	if (out->configured) {
		render(out);
	}
}

static void out_scale(void *d, struct wl_output *o, int32_t scale)
{
	struct output *out = d;
	out->scale = scale;
}

static const struct wl_output_listener output_listener = {
	.geometry = out_geometry, .mode = out_mode, .done = out_done, .scale = out_scale,
};

static void lock_locked(void *data, struct ext_session_lock_v1 *lock)
{
	L.locked = true;
}

static void lock_finished(void *data, struct ext_session_lock_v1 *lock)
{
	/* refused (another lock screen runs) or ended by the compositor */
	if (!L.locked) {
		fprintf(stderr, "portals-lock: the session is locked by another program\n");
	}
	L.finished = true;
	L.running = false;
}

static const struct ext_session_lock_v1_listener lock_listener = {
	lock_locked, lock_finished,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
		const char *iface, uint32_t version)
{
	if (!strcmp(iface, wl_compositor_interface.name)) {
		L.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		L.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, wl_seat_interface.name) && !L.seat) {
		L.seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(L.seat, &seat_listener, NULL);
	} else if (!strcmp(iface, wl_output_interface.name) && version >= 3) {
		struct output *o = calloc(1, sizeof(*o));
		o->global = name;
		o->scale = 1;
		o->wl_output = wl_registry_bind(reg, name, &wl_output_interface, 3);
		wl_output_add_listener(o->wl_output, &output_listener, o);
		wl_list_insert(L.outputs.prev, &o->link);
		create_lock_surface(o);
	} else if (!strcmp(iface, ext_session_lock_manager_v1_interface.name)) {
		L.lock_mgr = wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
	}
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	struct output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &L.outputs, link) {
		if (o->global == name) {
			destroy_output(o);
		}
	}
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

/* ------------------------------------------------------------- set-up */

static void load_user(void)
{
	struct passwd *pw = getpwuid(getuid());
	if (!pw) {
		snprintf(L.user, sizeof(L.user), "%s", getenv("USER") ? getenv("USER") : "");
		return;
	}
	snprintf(L.user, sizeof(L.user), "%s", pw->pw_name);
	if (pw->pw_gecos) {
		snprintf(L.full_name, sizeof(L.full_name), "%s", pw->pw_gecos);
		char *comma = strchr(L.full_name, ',');
		if (comma) {
			*comma = '\0';
		}
	}
	/* the user's picture: ~/.face, or AccountsService's (PNG only) */
	char path[1200];
	const char *tries[2] = { NULL, NULL };
	char face[1100], acc[1100];
	snprintf(face, sizeof(face), "%s/.face", pw->pw_dir);
	snprintf(acc, sizeof(acc), "/var/lib/AccountsService/icons/%s", pw->pw_name);
	tries[0] = face;
	tries[1] = acc;
	for (int i = 0; i < 2 && !L.avatar; i++) {
		snprintf(path, sizeof(path), "%s", tries[i]);
		if (access(path, R_OK) != 0) {
			continue;
		}
		cairo_surface_t *s = cairo_image_surface_create_from_png(path);
		if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) {
			L.avatar = s;
		} else {
			cairo_surface_destroy(s);
		}
	}
}

static void arm_clock(void)
{
	/* wake at the start of every minute */
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct itimerspec its = {
		.it_interval = { 60, 0 },
		.it_value = { now.tv_sec - now.tv_sec % 60 + 60, 0 },
	};
	timerfd_settime(L.clock_fd, TFD_TIMER_ABSTIME, &its, NULL);
}

static void on_signal(int sig)
{
	(void)sig;
	/* SIGTERM/SIGINT: just end; the session stays locked (that is the
	 * point of ext-session-lock) and the compositor starts us again. */
	_exit(1);
}

int main(int argc, char **argv)
{
	setlocale(LC_ALL, "");
	const char *wallpaper = getenv("PORTALS_LOCK_WALLPAPER");
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--wallpaper") && i + 1 < argc) {
			wallpaper = argv[++i];
		} else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			printf("usage: portals-lock [--wallpaper FILE.png]\n"
				"Locks the session (ext-session-lock-v1) until the password is given.\n");
			return 0;
		} else {
			fprintf(stderr, "portals-lock: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	/* keep the password out of swap and core dumps */
	mlock(L.password, sizeof(L.password));
	L.auth_fd = -1;
	wl_list_init(&L.outputs);
	load_user();
	if (wallpaper && *wallpaper) {
		cairo_surface_t *s = cairo_image_surface_create_from_png(wallpaper);
		if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) {
			L.wallpaper = s;
		} else {
			cairo_surface_destroy(s);
		}
	}
	L.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

	L.display = wl_display_connect(NULL);
	if (!L.display) {
		fprintf(stderr, "portals-lock: cannot connect to the Wayland display\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(L.display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(L.display);
	if (!L.compositor || !L.shm || !L.lock_mgr) {
		fprintf(stderr, "portals-lock: the compositor cannot lock the session "
			"(no ext-session-lock-v1)\n");
		return 1;
	}
	L.lock = ext_session_lock_manager_v1_lock(L.lock_mgr);
	ext_session_lock_v1_add_listener(L.lock, &lock_listener, NULL);
	struct output *o;
	wl_list_for_each(o, &L.outputs, link) {
		create_lock_surface(o);
	}
	wl_display_roundtrip(L.display);

	L.clock_fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
	L.delay_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	arm_clock();
	L.running = !L.finished;
	L.view = VIEW_CLOCK;
	if (L.running) {
		printf("portals-lock: locked\n");
		fflush(stdout);
	}
	while (L.running) {
		wl_display_flush(L.display);
		struct pollfd fds[4] = {
			{ wl_display_get_fd(L.display), POLLIN, 0 },
			{ L.clock_fd, POLLIN, 0 },
			{ L.delay_fd, POLLIN, 0 },
			{ L.auth_fd, POLLIN, 0 },
		};
		int timeout = -1;
		if (L.view == VIEW_PASSWORD) {
			long left = IDLE_BACK_MS - (now_ms() - L.last_input_ms);
			timeout = left > 0 ? (int)left : 0;
		} else if (L.view == VIEW_CHECKING) {
			timeout = 400;   /* the dots move */
		}
		if (wl_display_prepare_read(L.display) != 0) {
			wl_display_dispatch_pending(L.display);
			continue;
		}
		int n = poll(fds, L.auth_fd >= 0 ? 4 : 3, timeout);
		if (n < 0 && errno != EINTR) {
			wl_display_cancel_read(L.display);
			break;
		}
		if (n > 0 && (fds[0].revents & POLLIN)) {
			if (wl_display_read_events(L.display) < 0) {
				break;
			}
		} else {
			wl_display_cancel_read(L.display);
		}
		if (n > 0 && (fds[0].revents & (POLLERR | POLLHUP))) {
			break;
		}
		if (wl_display_dispatch_pending(L.display) < 0) {
			break;
		}
		uint64_t ticks;
		if (n > 0 && (fds[1].revents & POLLIN)) {
			if (read(L.clock_fd, &ticks, sizeof(ticks)) > 0 && L.view == VIEW_CLOCK) {
				render_all();
			}
		}
		if (n > 0 && (fds[2].revents & POLLIN)) {
			if (read(L.delay_fd, &ticks, sizeof(ticks)) > 0) {
				show_auth_result();
			}
		}
		if (n > 0 && L.auth_fd >= 0 && (fds[3].revents & (POLLIN | POLLHUP))) {
			auth_done();
		}
		if (L.view == VIEW_PASSWORD && now_ms() - L.last_input_ms >= IDLE_BACK_MS) {
			show_view(VIEW_CLOCK);
		} else if (L.view == VIEW_CHECKING && n == 0) {
			render_all();
		}
	}
	wipe_password();
	wl_display_flush(L.display);
	/* unlocked: 0; refused or lost the compositor: 1 (stays locked) */
	return L.lock == NULL && !L.finished ? 0 : (L.finished && !L.locked ? 0 : 1);
}
