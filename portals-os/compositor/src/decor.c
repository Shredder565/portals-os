/*
 * Title bars drawn by the compositor ("server-side decorations"), in the
 * Windows 11 layout: title on the left, minimise / maximise / close on the
 * right (46x32 each, close turns red on hover), rounded top corners, a 1px
 * outline. Colours come from compositor.conf (default: Portals dark brown).
 *
 * Each title bar is one small picture drawn with cairo/pango into memory and
 * handed to the wlroots scene graph. It is redrawn only when something that
 * shows in it changes (size, title, focus, hover, maximised).
 */
#define _POSIX_C_SOURCE 200809L
#include <drm_fourcc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <cairo.h>
#include <pango/pangocairo.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "server.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------- a wlr_buffer backed by cairo */

struct pc_cairo_buffer {
	struct wlr_buffer base;
	cairo_surface_t *surface;
};

static void cb_destroy(struct wlr_buffer *b)
{
	struct pc_cairo_buffer *cb = wl_container_of(b, cb, base);
	cairo_surface_destroy(cb->surface);
	free(cb);
}

static bool cb_begin(struct wlr_buffer *b, uint32_t flags, void **data,
		uint32_t *format, size_t *stride)
{
	struct pc_cairo_buffer *cb = wl_container_of(b, cb, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = cairo_image_surface_get_data(cb->surface);
	*format = DRM_FORMAT_ARGB8888;
	*stride = cairo_image_surface_get_stride(cb->surface);
	return true;
}

static void cb_end(struct wlr_buffer *b)
{
}

static const struct wlr_buffer_impl cb_impl = {
	.destroy = cb_destroy,
	.begin_data_ptr_access = cb_begin,
	.end_data_ptr_access = cb_end,
};

static struct pc_cairo_buffer *cb_create(int w, int h)
{
	struct pc_cairo_buffer *cb = calloc(1, sizeof(*cb));
	cb->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	if (cairo_surface_status(cb->surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(cb->surface);
		free(cb);
		return NULL;
	}
	wlr_buffer_init(&cb->base, &cb_impl, w, h);
	return cb;
}

/* ------------------------------------------------------------- drawing */

static void set_color(cairo_t *cr, struct pc_color c)
{
	cairo_set_source_rgba(cr, c.r, c.g, c.b, c.a);
}

static void rounded_top(cairo_t *cr, double x, double y, double w, double h, double r)
{
	cairo_new_path(cr);
	cairo_move_to(cr, x, y + h);
	cairo_line_to(cr, x, y + r);
	if (r > 0) {
		cairo_arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
	}
	cairo_line_to(cr, x + w - r, y);
	if (r > 0) {
		cairo_arc(cr, x + w - r, y + r, r, 1.5 * M_PI, 2 * M_PI);
	}
	cairo_line_to(cr, x + w, y + h);
	cairo_close_path(cr);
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

/* Button glyphs, 10x10 logical px like Segoe Fluent Icons' caption set.
 * (cx, cy) is the centre; lines snap to device pixels for sharpness. */
static void glyph(cairo_t *cr, enum pc_button b, bool maximized, double cx, double cy,
		double scale)
{
	double px = 1.0 / scale;               /* one device pixel */
	double s = 5;                          /* half size */
	double lw = fmax(1.0, round(scale)) / scale;
	cairo_set_line_width(cr, lw);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_SQUARE);
	/* snap the centre to the middle of a device pixel */
	cx = (floor(cx * scale) + 0.5) / scale;
	cy = (floor(cy * scale) + 0.5) / scale;
	cairo_new_path(cr);
	switch (b) {
	case PC_BTN_MIN:
		cairo_move_to(cr, cx - s, cy);
		cairo_line_to(cr, cx + s - px, cy);
		break;
	case PC_BTN_MAX:
		if (maximized) {
			/* "restore": a square with another one peeking out behind it */
			double o = 2;
			rounded_rect(cr, cx - s, cy - s + o, 2 * s - o, 2 * s - o, 1);
			cairo_stroke(cr);
			cairo_move_to(cr, cx - s + o, cy - s + o);
			cairo_line_to(cr, cx - s + o, cy - s + 1);
			cairo_arc(cr, cx - s + o + 1, cy - s + 1, 1, M_PI, 1.5 * M_PI);
			cairo_line_to(cr, cx + s - 1, cy - s);
			cairo_arc(cr, cx + s - 1, cy - s + 1, 1, 1.5 * M_PI, 2 * M_PI);
			cairo_line_to(cr, cx + s, cy + s - o - o);
		} else {
			rounded_rect(cr, cx - s, cy - s, 2 * s, 2 * s, 1);
		}
		break;
	case PC_BTN_CLOSE:
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_move_to(cr, cx - s, cy - s);
		cairo_line_to(cr, cx + s, cy + s);
		cairo_move_to(cr, cx + s, cy - s);
		cairo_line_to(cr, cx - s, cy + s);
		break;
	default:
		return;
	}
	cairo_stroke(cr);
}

static void draw_title(struct pc_view *view, cairo_t *cr, int W, float scale,
		bool active, bool square)
{
	const struct pc_theme *t = &view->server->config.theme;
	double r = square ? 0 : PC_RADIUS;
	int border = square ? 0 : 1;

	/* bar */
	rounded_top(cr, 0, 0, W, PC_TITLE_H + 1, r);
	cairo_save(cr);
	cairo_clip_preserve(cr);
	set_color(cr, active ? t->bar : t->bar_inactive);
	cairo_fill(cr);

	/* caption buttons, right to left: close, maximise, minimise */
	enum pc_button order[3] = { PC_BTN_CLOSE, PC_BTN_MAX, PC_BTN_MIN };
	for (int i = 0; i < 3; i++) {
		double bx = W - border - PC_BUTTON_W * (i + 1);
		enum pc_button b = order[i];
		bool hover = view->hover == b, pressed = view->pressed == b;
		struct pc_color fg = active ? t->text : t->text_inactive;
		if (hover || pressed) {
			if (b == PC_BTN_CLOSE) {
				struct pc_color red = t->close_hover;
				if (pressed) {
					red.a *= 0.85f;
				}
				set_color(cr, red);
				fg = (struct pc_color){ 1, 1, 1, 1 };
			} else {
				set_color(cr, pressed ? t->pressed : t->hover);
			}
			cairo_rectangle(cr, bx, 0, PC_BUTTON_W, PC_TITLE_H);
			cairo_fill(cr);
		}
		set_color(cr, fg);
		glyph(cr, b, view->maximized, bx + PC_BUTTON_W / 2.0, PC_TITLE_H / 2.0, scale);
	}
	cairo_restore(cr);

	/* outline along the rounded top */
	if (border) {
		rounded_top(cr, 0.5, 0.5, W - 1, PC_TITLE_H + 1, r);
		set_color(cr, active ? t->outline : t->outline_inactive);
		cairo_set_line_width(cr, 1);
		cairo_stroke(cr);
	}

	/* title text */
	const char *title = pc_view_title(view);
	int text_x = 12;
	int text_w = W - text_x - 3 * PC_BUTTON_W - 8;
	if (*title && text_w > 10) {
		PangoLayout *layout = pango_cairo_create_layout(cr);
		PangoFontDescription *font = pango_font_description_from_string(t->font);
		pango_layout_set_font_description(layout, font);
		pango_font_description_free(font);
		pango_layout_set_text(layout, title, -1);
		pango_layout_set_single_paragraph_mode(layout, TRUE);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
		pango_layout_set_width(layout, text_w * PANGO_SCALE);
		int tw, th;
		pango_layout_get_pixel_size(layout, &tw, &th);
		set_color(cr, active ? t->text : t->text_inactive);
		cairo_move_to(cr, text_x, (PC_TITLE_H - th) / 2.0);
		pango_cairo_show_layout(cr, layout);
		g_object_unref(layout);
	}
}

static struct wlr_buffer *render_title(struct pc_view *view, int W, float scale,
		bool active, bool square)
{
	int pw = (int)ceil(W * scale), ph = (int)ceil(PC_TITLE_H * scale);
	struct pc_cairo_buffer *cb = cb_create(pw, ph);
	if (!cb) {
		return NULL;
	}
	cairo_t *cr = cairo_create(cb->surface);
	cairo_scale(cr, scale, scale);
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
	cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_SLIGHT);
	cairo_set_font_options(cr, fo);
	cairo_font_options_destroy(fo);
	draw_title(view, cr, W, scale, active, square);
	cairo_destroy(cr);
	cairo_surface_flush(cb->surface);
	return &cb->base;
}

/* ---------------------------------------------------------------- shadow */

/* Eight small pictures shared by every window: four edge strips (stretched
 * along the edge) and four corners. */
static struct wlr_buffer *shadow_buf[8];
static float shadow_scale;

static double shadow_alpha(double d)
{
	/* d = 0 at the window edge, 1 at the outer end of the shadow */
	double t = 1 - d;
	return 0.32 * t * t;
}

/* Edges: 0 top, 1 bottom, 2 left, 3 right (stretched along the edge).
 * Corners: 4 top-left, 5 top-right (round, following the title bar's
 * rounded corners), 6 bottom-left, 7 bottom-right. */
static struct wlr_buffer *render_shadow_piece(int piece, float scale)
{
	double S = PC_SHADOW * scale, R = PC_RADIUS * scale;
	int top_corner = piece == 4 || piece == 5;
	int n = (int)ceil(top_corner ? S + R : S);
	/* edge strips are 8px long: a 1px strip blurs into nothing when stretched */
	int w = piece < 2 ? 8 : n, h = piece == 2 || piece == 3 ? 8 : n;
	if (piece >= 4) {
		w = h = n;
	}
	struct pc_cairo_buffer *cb = cb_create(w, h);
	if (!cb) {
		return NULL;
	}
	uint32_t *px = (uint32_t *)cairo_image_surface_get_data(cb->surface);
	int stride = cairo_image_surface_get_stride(cb->surface) / 4;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			double cx = x + 0.5, cy = y + 0.5, d;
			switch (piece) {
			case 0: d = (n - cy) / S; break;
			case 1: d = cy / S; break;
			case 2: d = (n - cx) / S; break;
			case 3: d = cx / S; break;
			/* distance from the corner's centre, minus the corner radius */
			case 4: d = (hypot(n - cx, n - cy) - R) / S; break;
			case 5: d = (hypot(cx, n - cy) - R) / S; break;
			case 6: d = hypot(n - cx, cy) / S; break;
			default: d = hypot(cx, cy) / S; break;
			}
			double a = d >= 1 ? 0 : shadow_alpha(d < 0 ? 0 : d);
			px[y * stride + x] = (uint32_t)(a * 255 + 0.5) << 24; /* black, premultiplied */
		}
	}
	cairo_surface_mark_dirty(cb->surface);
	return &cb->base;
}

static void ensure_shadow(float scale)
{
	if (shadow_buf[0] && shadow_scale == scale) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (shadow_buf[i]) {
			wlr_buffer_drop(shadow_buf[i]);
		}
		shadow_buf[i] = render_shadow_piece(i, scale);
	}
	shadow_scale = scale;
}

static bool no_input(struct wlr_scene_buffer *b, double *sx, double *sy)
{
	return false; /* clicks go through the shadow */
}

static void place_shadow(struct pc_view *view, bool show, bool active)
{
	struct pc_deco *d = &view->deco;
	int S = PC_SHADOW, R = PC_RADIUS, C = S + R;
	/* the frame in view coordinates: title bar on top, 1px outline around */
	int fx = -1, fy = -PC_TITLE_H, fw = view->w + 2, fh = view->h + PC_TITLE_H + 1;
	const int pos[8][4] = {
		{ fx + R, fy - S, fw - 2 * R, S }, { fx, fy + fh, fw, S },
		{ fx - S, fy + R, S, fh - R }, { fx + fw, fy + R, S, fh - R },
		{ fx - S, fy - S, C, C }, { fx + fw - R, fy - S, C, C },
		{ fx - S, fy + fh, S, S }, { fx + fw, fy + fh, S, S },
	};
	if (show) {
		ensure_shadow(pc_max_scale(view->server));
	}
	for (int i = 0; i < 8; i++) {
		struct wlr_scene_buffer *b = d->shadow[i];
		wlr_scene_node_set_enabled(&b->node, show);
		if (!show) {
			continue;
		}
		if (b->buffer != shadow_buf[i]) {
			wlr_scene_buffer_set_buffer(b, shadow_buf[i]);
		}
		wlr_scene_buffer_set_dest_size(b, pos[i][2], pos[i][3]);
		wlr_scene_node_set_position(&b->node, pos[i][0], pos[i][1]);
		wlr_scene_buffer_set_opacity(b, active ? 1.0f : 0.6f);
	}
}

void pc_deco_create(struct pc_view *view)
{
	struct pc_deco *d = &view->deco;
	d->tree = wlr_scene_tree_create(view->tree);
	wlr_scene_node_lower_to_bottom(&d->tree->node);
	d->tree->node.data = NULL;
	for (int i = 0; i < 8; i++) {
		d->shadow[i] = wlr_scene_buffer_create(d->tree, NULL);
		d->shadow[i]->point_accepts_input = no_input;
	}
	d->title = wlr_scene_buffer_create(d->tree, NULL);
	float black[4] = { 0, 0, 0, 1 };
	for (int i = 0; i < 3; i++) {
		d->border[i] = wlr_scene_rect_create(d->tree, 1, 1, black);
	}
	wlr_scene_node_set_enabled(&d->tree->node, false);
}

void pc_deco_destroy(struct pc_view *view)
{
	free(view->deco.drawn_title);
	view->deco.drawn_title = NULL;
	/* the scene nodes go away with view->tree */
}

static void color4(struct pc_color c, float out[4])
{
	/* the scene graph wants premultiplied alpha */
	out[0] = c.r * c.a;
	out[1] = c.g * c.a;
	out[2] = c.b * c.a;
	out[3] = c.a;
}

void pc_deco_update(struct pc_view *view)
{
	struct pc_deco *d = &view->deco;
	if (!d->tree) {
		return;
	}
	if (!view->ssd || view->fullscreen || view->w <= 0) {
		wlr_scene_node_set_enabled(&d->tree->node, false);
		return;
	}
	wlr_scene_node_set_enabled(&d->tree->node, true);
	struct pc_server *server = view->server;
	bool active = server->focused == view;
	bool square = view->maximized || view->snap != PC_SNAP_NONE;
	bool borders = !view->maximized;
	int off = borders ? 1 : 0;
	int W = view->w + 2 * off;
	float scale = pc_max_scale(server);
	const char *title = pc_view_title(view);

	bool redraw = d->drawn_w != W || d->drawn_scale != scale || d->drawn_active != active ||
		d->drawn_max != view->maximized || d->drawn_hover != view->hover ||
		d->drawn_pressed != view->pressed || !d->drawn_title ||
		strcmp(d->drawn_title, title) != 0 || d->drawn_square != square;
	if (redraw) {
		struct wlr_buffer *buf = render_title(view, W, scale, active, square);
		if (buf) {
			wlr_scene_buffer_set_buffer(d->title, buf);
			wlr_buffer_drop(buf);
		}
		wlr_scene_buffer_set_dest_size(d->title, W, PC_TITLE_H);
		d->drawn_w = W;
		d->drawn_scale = scale;
		d->drawn_active = active;
		d->drawn_max = view->maximized;
		d->drawn_square = square;
		d->drawn_hover = view->hover;
		d->drawn_pressed = view->pressed;
		free(d->drawn_title);
		d->drawn_title = strdup(title);
	}
	wlr_scene_node_set_position(&d->title->node, -off, -PC_TITLE_H);

	const struct pc_theme *t = &server->config.theme;
	float c[4];
	color4(active ? t->outline : t->outline_inactive, c);
	for (int i = 0; i < 3; i++) {
		wlr_scene_node_set_enabled(&d->border[i]->node, borders);
		wlr_scene_rect_set_color(d->border[i], c);
	}
	place_shadow(view, borders, active);
	if (borders) {
		wlr_scene_node_set_position(&d->border[0]->node, -1, 0);
		wlr_scene_rect_set_size(d->border[0], 1, view->h);
		wlr_scene_node_set_position(&d->border[1]->node, view->w, 0);
		wlr_scene_rect_set_size(d->border[1], 1, view->h);
		wlr_scene_node_set_position(&d->border[2]->node, -1, view->h);
		wlr_scene_rect_set_size(d->border[2], view->w + 2, 1);
	}
}

enum pc_part pc_deco_part_at(struct pc_view *view, double lx, double ly)
{
	if (!view->ssd || view->fullscreen) {
		return PC_PART_NONE;
	}
	int off = view->maximized ? 0 : 1;
	double x = lx - (view->x - off), y = ly - (view->y - PC_TITLE_H);
	int W = view->w + 2 * off;
	if (y < 0 || y >= PC_TITLE_H || x < 0 || x >= W) {
		return PC_PART_NONE;
	}
	double from_right = W - off - x;
	if (from_right >= 0 && from_right < PC_BUTTON_W) {
		return PC_PART_BTN_CLOSE;
	}
	if (from_right >= PC_BUTTON_W && from_right < 2 * PC_BUTTON_W) {
		return PC_PART_BTN_MAX;
	}
	if (from_right >= 2 * PC_BUTTON_W && from_right < 3 * PC_BUTTON_W) {
		return PC_PART_BTN_MIN;
	}
	return PC_PART_TITLE;
}

/* ------------------------------------------------------ Alt+Tab panel */

#define SW_W 520
#define SW_ROW 40
#define SW_PAD 12

struct wlr_buffer *pc_draw_switcher(struct pc_server *server, float scale,
		int *out_w, int *out_h)
{
	const struct pc_theme *t = &server->config.theme;
	int n = 0;
	struct pc_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->mapped) {
			n++;
		}
	}
	if (n == 0) {
		return NULL;
	}
	int W = SW_W, H = 2 * SW_PAD + n * SW_ROW;
	struct pc_cairo_buffer *cb = cb_create((int)ceil(W * scale), (int)ceil(H * scale));
	if (!cb) {
		return NULL;
	}
	cairo_t *cr = cairo_create(cb->surface);
	cairo_scale(cr, scale, scale);
	rounded_rect(cr, 0.5, 0.5, W - 1, H - 1, PC_RADIUS);
	struct pc_color bg = t->bar;
	bg.a = 0.97f;
	set_color(cr, bg);
	cairo_fill_preserve(cr);
	set_color(cr, t->outline);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);

	PangoFontDescription *font = pango_font_description_from_string(t->font);
	int i = 0;
	wl_list_for_each(view, &server->views, link) {
		if (!view->mapped) {
			continue;
		}
		double y = SW_PAD + i * SW_ROW;
		bool sel = i == server->switch_index;
		if (sel) {
			rounded_rect(cr, SW_PAD / 2.0, y + 2, W - SW_PAD, SW_ROW - 4, 4);
			set_color(cr, t->accent);
			cairo_fill(cr);
		}
		PangoLayout *layout = pango_cairo_create_layout(cr);
		pango_layout_set_font_description(layout, font);
		const char *title = pc_view_title(view);
		pango_layout_set_text(layout, *title ? title : pc_view_app_id(view), -1);
		pango_layout_set_single_paragraph_mode(layout, TRUE);
		pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
		pango_layout_set_width(layout, (W - 3 * SW_PAD) * PANGO_SCALE);
		int tw, th;
		pango_layout_get_pixel_size(layout, &tw, &th);
		struct pc_color fg = sel ? (struct pc_color){ 1, 1, 1, 1 } :
			(view->minimized ? t->text_inactive : t->text);
		set_color(cr, fg);
		cairo_move_to(cr, SW_PAD * 1.5, y + (SW_ROW - th) / 2.0);
		pango_cairo_show_layout(cr, layout);
		g_object_unref(layout);
		i++;
	}
	pango_font_description_free(font);
	cairo_destroy(cr);
	cairo_surface_flush(cb->surface);
	*out_w = W;
	*out_h = H;
	return &cb->base;
}

/* "This PC is locked": shown on the lock cover when no lock screen program
 * is running (it died, or is starting). W x H logical px, centred text. */
struct wlr_buffer *pc_draw_lock_notice(struct pc_server *server, int W, int H, float scale)
{
	int pw = (int)ceil(W * scale), ph = (int)ceil(H * scale);
	struct pc_cairo_buffer *cb = cb_create(pw, ph);
	if (!cb) {
		return NULL;
	}
	cairo_t *cr = cairo_create(cb->surface);
	cairo_scale(cr, scale, scale);
	struct pc_color fg = { 0xF3 / 255.0f, 0xE6 / 255.0f, 0xD6 / 255.0f, 1 };
	struct pc_color accent = server->config.theme.accent;

	/* a padlock */
	double cx = W / 2.0, top = 8;
	set_color(cr, accent);
	cairo_set_line_width(cr, 4);
	cairo_new_path(cr);
	cairo_arc(cr, cx, top + 16, 11, M_PI, 2 * M_PI);
	cairo_line_to(cr, cx + 11, top + 26);
	cairo_move_to(cr, cx - 11, top + 26);
	cairo_line_to(cr, cx - 11, top + 16);
	cairo_stroke(cr);
	rounded_rect(cr, cx - 17, top + 26, 34, 26, 4);
	cairo_fill(cr);

	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_from_string("Noto Sans SemiBold 20");
	pango_layout_set_font_description(layout, fd);
	pango_layout_set_text(layout, "This PC is locked", -1);
	int tw, th;
	pango_layout_get_pixel_size(layout, &tw, &th);
	set_color(cr, fg);
	cairo_move_to(cr, (W - tw) / 2.0, top + 66);
	pango_cairo_show_layout(cr, layout);
	pango_font_description_free(fd);

	fd = pango_font_description_from_string("Noto Sans 11");
	pango_layout_set_font_description(layout, fd);
	pango_layout_set_text(layout, "Press a key or click to show the sign-in screen", -1);
	int tw2, th2;
	pango_layout_get_pixel_size(layout, &tw2, &th2);
	fg.a = 0.8f;
	set_color(cr, fg);
	cairo_move_to(cr, (W - tw2) / 2.0, top + 66 + th + 10);
	pango_cairo_show_layout(cr, layout);
	pango_font_description_free(fd);
	g_object_unref(layout);
	cairo_destroy(cr);
	cairo_surface_flush(cb->surface);
	return &cb->base;
}
