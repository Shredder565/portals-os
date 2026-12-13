/*
 * Settings. Files are read in this order, later ones win:
 *   /etc/default/keyboard            (only XKBLAYOUT, XKBVARIANT, XKBOPTIONS, XKBMODEL)
 *   /etc/portals/compositor.conf
 *   ~/.config/portals/compositor.conf
 *   --config FILE                    (tests)
 *
 * Format: "key = value", one per line, '#' starts a comment. Unknown keys and
 * broken lines are reported on stderr and skipped; a bad file never stops the
 * compositor. "autostart = command" may be given many times (it adds a line);
 * "autostart =" with nothing clears the list collected so far.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "config.h"

static struct pc_color rgb(unsigned hex, float a)
{
	return (struct pc_color){ ((hex >> 16) & 0xff) / 255.0f,
		((hex >> 8) & 0xff) / 255.0f, (hex & 0xff) / 255.0f, a };
}

/* Colours match the Aurorae themes in portals/share/aurorae (gen_themes.py). */
static void theme_dark(struct pc_theme *t)
{
	t->bar = rgb(0x33231A, 1);
	t->bar_inactive = rgb(0x2B1D14, 1);
	t->text = rgb(0xF3E6D6, 1);
	t->text_inactive = rgb(0xB79C82, 1);
	t->outline = rgb(0x4E3A2C, 1);
	t->outline_inactive = rgb(0x3E2C20, 1);
	t->hover = rgb(0xF3E6D6, 0.09f);
	t->pressed = rgb(0xF3E6D6, 0.05f);
	t->close_hover = rgb(0xC42B1C, 1);
	t->accent = rgb(0xE8731A, 1);
	t->background = rgb(0x1A110B, 1);
}

static void theme_light(struct pc_theme *t)
{
	t->bar = rgb(0xE9D7C0, 1);
	t->bar_inactive = rgb(0xF0E4D4, 1);
	t->text = rgb(0x3B2717, 1);
	t->text_inactive = rgb(0x7A5C43, 1);
	t->outline = rgb(0xCDB79C, 1);
	t->outline_inactive = rgb(0xDDCDB9, 1);
	t->hover = rgb(0x3B2717, 0.09f);
	t->pressed = rgb(0x3B2717, 0.05f);
	t->close_hover = rgb(0xC42B1C, 1);
	t->accent = rgb(0xE8731A, 1);
	t->background = rgb(0xD9C3A5, 1);
}

void pc_config_defaults(struct pc_config *c)
{
	memset(c, 0, sizeof(*c));
	theme_dark(&c->theme);
	snprintf(c->theme.font, sizeof(c->theme.font), "%s", "Noto Sans 10");
	c->repeat_rate = 25;
	c->repeat_delay = 600;
	c->scale = 1.0;
	snprintf(c->shell, sizeof(c->shell), "%s", "portals shell");
	/* media keys change the value and show the shell's volume/brightness flyout */
	static const char *const keys[5] = {
		"portals shell --osd volume-up", "portals shell --osd volume-down",
		"portals shell --osd volume-mute", "portals shell --osd brightness-up",
		"portals shell --osd brightness-down",
	};
	for (int i = 0; i < 5; i++) {
		snprintf(c->on_key[i], sizeof(c->on_key[i]), "%s", keys[i]);
	}
	snprintf(c->terminal, sizeof(c->terminal), "%s",
		"portals terminal || konsole || foot || xterm");
	c->cursor_size = 24;
	c->xwayland = true;
	c->server_side_decorations = true;
	c->output_persist = true;
	snprintf(c->lock_command, sizeof(c->lock_command), "%s", "portals-lock");
	c->lock_restart = true;
	c->lock_before_sleep = true;
	c->lock_logind_unlock = true;
	c->screen_off_secs = 10 * 60;   /* Windows 11 on mains power */
	c->lock_secs = 10 * 60;         /* sign-in needed once the screen went off */
	c->locked_screen_off_secs = 60; /* the lock screen turns off after a minute */
	c->night_light = 0;
	c->night_temp = 4500;
	c->night_from = 21 * 60;
	c->night_to = 7 * 60;
	c->tap_to_click = true;         /* Windows touchpad defaults */
	c->natural_scroll = true;
	c->mouse_natural_scroll = false;
	c->disable_while_typing = true;
	c->virtual_input = true;
	c->allow_tearing = true;
}

int pc_parse_duration(const char *v)
{
	if (!*v || !strcmp(v, "never") || !strcmp(v, "off") || !strcmp(v, "no")) {
		return 0;
	}
	char *end;
	double n = strtod(v, &end);
	if (end == v || n < 0) {
		return -1;
	}
	while (*end == ' ') {
		end++;
	}
	double mul = 60;
	if (*end == 's') {
		mul = 1;
	} else if (*end == 'h') {
		mul = 3600;
	} else if (*end == 'm' || !*end) {
		mul = 60;
	} else {
		return -1;
	}
	double secs = n * mul;
	return secs > 7 * 24 * 3600 ? -1 : (int)(secs + 0.5);
}

static bool parse_clock(const char *v, int *minutes)
{
	int h, m;
	if (sscanf(v, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
		return false;
	}
	*minutes = h * 60 + m;
	return true;
}

static const char *const transforms[] = {
	"normal", "90", "180", "270", "flipped", "flipped-90", "flipped-180", "flipped-270",
};

void pc_config_finish(struct pc_config *c)
{
	for (int i = 0; i < c->n_autostart; i++) {
		free(c->autostart[i]);
	}
	c->n_autostart = 0;
}

bool pc_parse_color(const char *s, struct pc_color *out)
{
	/* #RRGGBB or #RRGGBBAA */
	if (s[0] == '#') {
		s++;
	}
	size_t n = strlen(s);
	if (n != 6 && n != 8) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if (!isxdigit((unsigned char)s[i])) {
			return false;
		}
	}
	unsigned long v = strtoul(s, NULL, 16);
	if (n == 6) {
		*out = rgb((unsigned)v, 1);
	} else {
		*out = rgb((unsigned)(v >> 8), (v & 0xff) / 255.0f);
	}
	return true;
}

static bool parse_bool(const char *v, bool *out)
{
	if (!strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "on") || !strcmp(v, "1")) {
		*out = true;
		return true;
	}
	if (!strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "off") || !strcmp(v, "0")) {
		*out = false;
		return true;
	}
	return false;
}

static char *trim(char *s)
{
	while (isspace((unsigned char)*s)) {
		s++;
	}
	char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) {
		*--e = '\0';
	}
	return s;
}

static void copy(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src);
}

static struct pc_output_rule *rule_named(struct pc_config *c, const char *name)
{
	for (int i = 0; i < c->n_rules; i++) {
		if (!strcmp(c->rules[i].name, name)) {
			return &c->rules[i];
		}
	}
	if (c->n_rules == PC_MAX_OUTPUT_RULES) {
		return NULL;
	}
	struct pc_output_rule *r = &c->rules[c->n_rules++];
	memset(r, 0, sizeof(*r));
	r->transform = -1;
	copy(r->name, sizeof(r->name), name);
	return r;
}

/* output.NAME.mode = 1920x1080[@60] | .scale = 1.5 | .position = X,Y | .enabled = no */
static bool set_output_key(struct pc_config *c, const char *key, const char *v)
{
	char name[32];
	const char *dot = strrchr(key, '.');
	if (!dot || dot == key || (size_t)(dot - key) >= sizeof(name)) {
		return false;
	}
	memcpy(name, key, dot - key);
	name[dot - key] = '\0';
	struct pc_output_rule *r = rule_named(c, name);
	if (!r) {
		return false;
	}
	const char *what = dot + 1;
	if (!strcmp(what, "mode")) {
		double hz = 0;
		int n = sscanf(v, "%dx%d@%lf", &r->width, &r->height, &hz);
		r->refresh_mhz = (int)(hz * 1000);
		return n >= 2 && r->width > 0 && r->height > 0;
	} else if (!strcmp(what, "scale")) {
		r->scale = atof(v);
		return r->scale >= 0.5 && r->scale <= 4;
	} else if (!strcmp(what, "position")) {
		r->has_pos = sscanf(v, "%d,%d", &r->x, &r->y) == 2;
		return r->has_pos;
	} else if (!strcmp(what, "enabled")) {
		bool on;
		if (!parse_bool(v, &on)) {
			return false;
		}
		r->disabled = !on;
		return true;
	} else if (!strcmp(what, "transform")) {
		for (int i = 0; i < 8; i++) {
			if (!strcmp(v, transforms[i])) {
				r->transform = i;
				return true;
			}
		}
		return false;
	}
	return false;
}

static bool set_key(struct pc_config *c, const char *k, const char *v)
{
	struct pc_theme *t = &c->theme;
	static const struct { const char *key; size_t off; } colors[] = {
		{ "titlebar_active", offsetof(struct pc_theme, bar) },
		{ "titlebar_inactive", offsetof(struct pc_theme, bar_inactive) },
		{ "title_text_active", offsetof(struct pc_theme, text) },
		{ "title_text_inactive", offsetof(struct pc_theme, text_inactive) },
		{ "border_active", offsetof(struct pc_theme, outline) },
		{ "border_inactive", offsetof(struct pc_theme, outline_inactive) },
		{ "button_hover", offsetof(struct pc_theme, hover) },
		{ "button_pressed", offsetof(struct pc_theme, pressed) },
		{ "close_hover", offsetof(struct pc_theme, close_hover) },
		{ "accent", offsetof(struct pc_theme, accent) },
		{ "background", offsetof(struct pc_theme, background) },
	};
	for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); i++) {
		if (!strcmp(k, colors[i].key)) {
			return pc_parse_color(v, (struct pc_color *)((char *)t + colors[i].off));
		}
	}
	if (!strcmp(k, "theme")) {
		if (!strcmp(v, "dark")) {
			theme_dark(t);
		} else if (!strcmp(v, "light")) {
			theme_light(t);
		} else {
			return false;
		}
	} else if (!strcmp(k, "title_font")) {
		copy(t->font, sizeof(t->font), v);
	} else if (!strcmp(k, "keyboard_layout")) {
		copy(c->kb_layout, sizeof(c->kb_layout), v);
	} else if (!strcmp(k, "keyboard_variant")) {
		copy(c->kb_variant, sizeof(c->kb_variant), v);
	} else if (!strcmp(k, "keyboard_options")) {
		copy(c->kb_options, sizeof(c->kb_options), v);
	} else if (!strcmp(k, "keyboard_model")) {
		copy(c->kb_model, sizeof(c->kb_model), v);
	} else if (!strcmp(k, "repeat_rate")) {
		c->repeat_rate = atoi(v);
	} else if (!strcmp(k, "repeat_delay")) {
		c->repeat_delay = atoi(v);
	} else if (!strcmp(k, "scale")) {
		double s = atof(v);
		if (s < 0.5 || s > 4) {
			return false;
		}
		c->scale = s;
	} else if (!strcmp(k, "shell")) {
		copy(c->shell, sizeof(c->shell), v);
	} else if (!strcmp(k, "terminal")) {
		copy(c->terminal, sizeof(c->terminal), v);
	} else if (!strcmp(k, "on_super_tap")) {
		copy(c->on_super_tap, sizeof(c->on_super_tap), v);
	} else if (!strcmp(k, "on_volume_up")) {
		copy(c->on_key[0], sizeof(c->on_key[0]), v);
	} else if (!strcmp(k, "on_volume_down")) {
		copy(c->on_key[1], sizeof(c->on_key[1]), v);
	} else if (!strcmp(k, "on_volume_mute")) {
		copy(c->on_key[2], sizeof(c->on_key[2]), v);
	} else if (!strcmp(k, "on_brightness_up")) {
		copy(c->on_key[3], sizeof(c->on_key[3]), v);
	} else if (!strcmp(k, "on_brightness_down")) {
		copy(c->on_key[4], sizeof(c->on_key[4]), v);
	} else if (!strcmp(k, "cursor_theme")) {
		copy(c->cursor_theme, sizeof(c->cursor_theme), v);
	} else if (!strcmp(k, "cursor_size")) {
		c->cursor_size = atoi(v);
	} else if (!strcmp(k, "xwayland")) {
		return parse_bool(v, &c->xwayland);
	} else if (!strcmp(k, "server_side_decorations")) {
		return parse_bool(v, &c->server_side_decorations);
	} else if (!strcmp(k, "autostart")) {
		if (!*v) {
			pc_config_finish(c);
		} else if (c->n_autostart < PC_MAX_AUTOSTART) {
			c->autostart[c->n_autostart++] = strdup(v);
		}
	} else if (!strcmp(k, "output_persist")) {
		return parse_bool(v, &c->output_persist);
	} else if (!strcmp(k, "lock_command")) {
		copy(c->lock_command, sizeof(c->lock_command), v);
	} else if (!strcmp(k, "lock_restart")) {
		return parse_bool(v, &c->lock_restart);
	} else if (!strcmp(k, "lock_before_sleep")) {
		return parse_bool(v, &c->lock_before_sleep);
	} else if (!strcmp(k, "lock_logind_unlock")) {
		return parse_bool(v, &c->lock_logind_unlock);
	} else if (!strcmp(k, "screen_off_after")) {
		return (c->screen_off_secs = pc_parse_duration(v)) >= 0;
	} else if (!strcmp(k, "lock_after")) {
		return (c->lock_secs = pc_parse_duration(v)) >= 0;
	} else if (!strcmp(k, "locked_screen_off_after")) {
		return (c->locked_screen_off_secs = pc_parse_duration(v)) >= 0;
	} else if (!strcmp(k, "night_light")) {
		bool on;
		if (!strcmp(v, "schedule") || !strcmp(v, "auto")) {
			c->night_light = 2;
		} else if (parse_bool(v, &on)) {
			c->night_light = on ? 1 : 0;
		} else {
			return false;
		}
	} else if (!strcmp(k, "night_light_temperature")) {
		c->night_temp = atoi(v);
		return c->night_temp >= 1000 && c->night_temp <= 6500;
	} else if (!strcmp(k, "night_light_from")) {
		return parse_clock(v, &c->night_from);
	} else if (!strcmp(k, "night_light_to")) {
		return parse_clock(v, &c->night_to);
	} else if (!strcmp(k, "touchpad_tap")) {
		return parse_bool(v, &c->tap_to_click);
	} else if (!strcmp(k, "touchpad_natural_scroll")) {
		return parse_bool(v, &c->natural_scroll);
	} else if (!strcmp(k, "mouse_natural_scroll")) {
		return parse_bool(v, &c->mouse_natural_scroll);
	} else if (!strcmp(k, "touchpad_disable_while_typing")) {
		return parse_bool(v, &c->disable_while_typing);
	} else if (!strcmp(k, "virtual_input")) {
		return parse_bool(v, &c->virtual_input);
	} else if (!strcmp(k, "allow_tearing")) {
		return parse_bool(v, &c->allow_tearing);
	} else if (!strncmp(k, "output.", 7)) {
		return set_output_key(c, k + 7, v);
	} else {
		return false;
	}
	return true;
}

bool pc_config_load(struct pc_config *c, const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[1024];
	int lineno = 0;
	while (fgets(line, sizeof(line), f)) {
		lineno++;
		char *s = trim(line);
		if (!*s || *s == '#' || *s == ';' || *s == '[') {
			continue; /* blank, comment or an ini-style [section] header */
		}
		char *eq = strchr(s, '=');
		if (!eq) {
			fprintf(stderr, "portals-compositor: %s:%d: no '=', skipped\n", path, lineno);
			continue;
		}
		*eq = '\0';
		char *k = trim(s), *v = trim(eq + 1);
		if (!set_key(c, k, v)) {
			fprintf(stderr, "portals-compositor: %s:%d: bad setting '%s', skipped\n",
				path, lineno, k);
		}
	}
	fclose(f);
	return true;
}

/* Debian's keyboard settings (written by the installer / localectl). */
void pc_config_load_keyboard_defaults(struct pc_config *c, const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *s = trim(line);
		char *eq = strchr(s, '=');
		if (*s == '#' || !eq) {
			continue;
		}
		*eq = '\0';
		char *v = trim(eq + 1);
		size_t n = strlen(v);
		if (n >= 2 && (v[0] == '"' || v[0] == '\'') && v[n - 1] == v[0]) {
			v[n - 1] = '\0';
			v++;
		}
		if (!strcmp(s, "XKBLAYOUT")) {
			copy(c->kb_layout, sizeof(c->kb_layout), v);
		} else if (!strcmp(s, "XKBVARIANT")) {
			copy(c->kb_variant, sizeof(c->kb_variant), v);
		} else if (!strcmp(s, "XKBOPTIONS")) {
			copy(c->kb_options, sizeof(c->kb_options), v);
		} else if (!strcmp(s, "XKBMODEL")) {
			copy(c->kb_model, sizeof(c->kb_model), v);
		}
	}
	fclose(f);
}

const struct pc_output_rule *pc_config_rule_for(const struct pc_config *c,
		const char *output_name)
{
	const struct pc_output_rule *any = NULL;
	for (int i = 0; i < c->n_rules; i++) {
		if (!strcmp(c->rules[i].name, output_name)) {
			return &c->rules[i];
		}
		if (!strcmp(c->rules[i].name, "*")) {
			any = &c->rules[i];
		}
	}
	return any;
}

/* Rewrites PATH: lines for which drop() is true go, then APPEND is added.
 * Written to a temporary file first, then renamed; the directory is made. */
static bool rewrite_file(const char *path, bool (*drop)(const char *line, const void *ctx),
		const void *ctx, const char *append)
{
	char tmp[1100];
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", path);
	for (char *p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(dir, 0755);
			*p = '/';
		}
	}
	FILE *out = fopen(tmp, "w");
	if (!out) {
		return false;
	}
	FILE *in = fopen(path, "r");
	if (in) {
		char line[1024];
		while (fgets(line, sizeof(line), in)) {
			const char *s = line;
			while (isspace((unsigned char)*s)) {
				s++;
			}
			if (drop(s, ctx)) {
				continue;
			}
			fputs(line, out);
			if (!strchr(line, '\n')) {
				fputc('\n', out);
			}
		}
		fclose(in);
	}
	fputs(append, out);
	bool ok = fclose(out) == 0;
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		unlink(tmp);
	}
	return ok;
}

static bool drop_prefix(const char *line, const void *ctx)
{
	return !strncmp(line, ctx, strlen(ctx));
}

/* Rewrite one screen's "output.NAME.*" lines in PATH (other lines are kept
 * as they are), so a change made in Settings or with wlr-randr survives the
 * next sign-in. */
bool pc_config_save_output(const char *path, const struct pc_output_rule *r)
{
	char prefix[64];
	snprintf(prefix, sizeof(prefix), "output.%s.", r->name);
	char add[512] = "";
	size_t n = 0;
#define ADD(...) n += snprintf(add + n, n < sizeof(add) ? sizeof(add) - n : 0, __VA_ARGS__)
	if (r->disabled) {
		ADD("%senabled = no\n", prefix);
	} else {
		if (r->width > 0) {
			if (r->refresh_mhz > 0) {
				ADD("%smode = %dx%d@%.3f\n", prefix, r->width, r->height,
					r->refresh_mhz / 1000.0);
			} else {
				ADD("%smode = %dx%d\n", prefix, r->width, r->height);
			}
		}
		if (r->scale > 0) {
			ADD("%sscale = %g\n", prefix, r->scale);
		}
		if (r->has_pos) {
			ADD("%sposition = %d,%d\n", prefix, r->x, r->y);
		}
		if (r->transform > 0 && r->transform < 8) {
			ADD("%stransform = %s\n", prefix, transforms[r->transform]);
		}
	}
#undef ADD
	return rewrite_file(path, drop_prefix, prefix, add);
}

static bool drop_key(const char *line, const void *ctx)
{
	const char *key = ctx;
	size_t n = strlen(key);
	if (strncmp(line, key, n)) {
		return false;
	}
	const char *p = line + n;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	return *p == '=';
}

bool pc_config_set(struct pc_config *c, const char *key, const char *value)
{
	return set_key(c, key, value);
}

/* "portals-compositor config set KEY VALUE": one line in the user's file. */
bool pc_config_set_key(const char *path, const char *key, const char *value)
{
	char add[1024];
	snprintf(add, sizeof(add), "%s = %s\n", key, value);
	return rewrite_file(path, drop_key, key, add);
}
