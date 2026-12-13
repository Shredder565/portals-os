/* compositor.conf: simple "key = value" settings. See config.c. */
#ifndef PORTALS_COMPOSITOR_CONFIG_H
#define PORTALS_COMPOSITOR_CONFIG_H

#include <stdbool.h>

#define PC_MAX_AUTOSTART 32
#define PC_MAX_OUTPUT_RULES 16

struct pc_color {
	float r, g, b, a;
};

struct pc_theme {
	struct pc_color bar, bar_inactive;         /* title bar background */
	struct pc_color text, text_inactive;       /* title text and button glyphs */
	struct pc_color outline, outline_inactive; /* 1px window border */
	struct pc_color hover, pressed;            /* caption button highlight */
	struct pc_color close_hover;               /* close button turns red */
	struct pc_color accent;                    /* snap preview, Alt+Tab selection */
	struct pc_color background;                /* desktop when no wallpaper */
	char font[64];                             /* pango font, e.g. "Noto Sans 9" */
};

struct pc_output_rule {
	char name[32];     /* e.g. HDMI-A-1, or * for all */
	int width, height, refresh_mhz;
	double scale;      /* 0 = not set */
	int x, y;
	bool has_pos, disabled;
	int transform;     /* enum wl_output_transform; -1 = not set */
};

struct pc_config {
	struct pc_theme theme;
	char kb_layout[64], kb_variant[64], kb_options[128], kb_model[32];
	int repeat_rate, repeat_delay;
	double scale;
	char shell[256];         /* the Portals shell (taskbar, Start) */
	char terminal[256];      /* fallback and Ctrl+Alt+T */
	char on_super_tap[256];  /* run when the Windows key is tapped alone */
	/* media keys: volume up, down, mute, brightness up, down (PC_KEY_* order) */
	char on_key[5][256];
	char cursor_theme[64];
	int cursor_size;
	bool xwayland;
	bool server_side_decorations;
	char *autostart[PC_MAX_AUTOSTART];
	int n_autostart;
	struct pc_output_rule rules[PC_MAX_OUTPUT_RULES];
	int n_rules;
	bool output_persist;     /* save display changes to the user's compositor.conf */
	char user_config[1024];  /* that file */

	/* lock screen and idle */
	char lock_command[256];  /* the lock screen program (ext-session-lock client) */
	bool lock_restart;       /* start the lock screen again if it dies */
	bool lock_before_sleep;
	bool lock_logind_unlock; /* loginctl unlock-session ends a lock nobody shows */
	int screen_off_secs;     /* 0 = never */
	int lock_secs;           /* 0 = never */
	int locked_screen_off_secs;

	/* night light: 0 off, 1 always on, 2 on a schedule */
	int night_light;
	int night_temp;          /* Kelvin */
	int night_from, night_to;  /* minutes after midnight */

	/* input */
	bool tap_to_click, natural_scroll, mouse_natural_scroll, disable_while_typing;
	bool virtual_input;      /* virtual keyboard/pointer protocols (remote desktop, IMEs) */
	bool allow_tearing;      /* full-screen games that ask for it */
};

void pc_config_defaults(struct pc_config *c);
/* Returns false when the file does not exist; bad lines are skipped. */
bool pc_config_load(struct pc_config *c, const char *path);
void pc_config_load_keyboard_defaults(struct pc_config *c, const char *path);
void pc_config_finish(struct pc_config *c);
const struct pc_output_rule *pc_config_rule_for(const struct pc_config *c,
	const char *output_name);
bool pc_parse_color(const char *s, struct pc_color *out);
/* "10" = minutes, "30s" seconds, "1h", "0"/"never"/"off": -> seconds, -1 = bad */
int pc_parse_duration(const char *v);
/* Rewrite the output.NAME.* lines of one screen in a config file. */
bool pc_config_save_output(const char *path, const struct pc_output_rule *r);
/* Sets one key in a config file (replacing its line) / in memory. */
bool pc_config_set_key(const char *path, const char *key, const char *value);
bool pc_config_set(struct pc_config *c, const char *key, const char *value);

#endif
