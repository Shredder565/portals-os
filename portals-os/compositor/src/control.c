/*
 * A small control socket for tests (and later, maybe, the shell). It is off
 * unless portals-compositor is started with --control PATH (or with
 * PORTALS_COMPOSITOR_CONTROL set). The socket is only accessible to the
 * user running the compositor.
 *
 * One command per connection, one line; the answer ends with "ok" or
 * "error: ...". Commands:
 *   ping                      -> pong
 *   windows                   one line per window: title=..<TAB>x=..<TAB>...
 *   outputs                   one line per screen, with its usable area
 *   key COMBO                 a shortcut, e.g. key super+Left, key alt+F4
 *   keyhold COMBO             the same, modifiers stay held (Alt+Tab list stays up)
 *   keyrelease                let go of all modifiers
 *   pointer X Y               move the pointer
 *   button press|release      left mouse button
 *   click X Y / dblclick X Y  left click / double click at X Y
 *   drag X1 Y1 X2 Y2          press at 1, move to 2 in steps, release
 *   cursor                    where the pointer is
 *   lock                      lock now (like Win+L)
 *   lockstate                 unlocked | locked | locked-no-locker
 *   output NAME mode WxH[@Hz] | scale S | position X,Y | transform T | enable | disable
 *   nightlight [HH:MM]        night light colour temperature now (or at HH:MM)
 *   quit                      end the compositor
 *
 * "portals-compositor msg COMMAND..." sends a command and prints the answer.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "server.h"

struct conn {
	struct pc_server *server;
	int fd;
	struct wl_event_source *source;
	char buf[512];
	size_t len;
};

static void reply(int fd, const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		ssize_t r = write(fd, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
		(void)r;
	}
}

static bool parse_combo(const char *combo, uint32_t *mods, xkb_keysym_t *sym)
{
	char tmp[128];
	snprintf(tmp, sizeof(tmp), "%s", combo);
	*mods = 0;
	*sym = XKB_KEY_NoSymbol;
	char *save = NULL;
	for (char *part = strtok_r(tmp, "+", &save); part; part = strtok_r(NULL, "+", &save)) {
		if (!strcasecmp(part, "super") || !strcasecmp(part, "win") ||
				!strcasecmp(part, "logo")) {
			*mods |= WLR_MODIFIER_LOGO;
		} else if (!strcasecmp(part, "alt")) {
			*mods |= WLR_MODIFIER_ALT;
		} else if (!strcasecmp(part, "ctrl") || !strcasecmp(part, "control")) {
			*mods |= WLR_MODIFIER_CTRL;
		} else if (!strcasecmp(part, "shift")) {
			*mods |= WLR_MODIFIER_SHIFT;
		} else {
			*sym = xkb_keysym_from_name(part, XKB_KEYSYM_NO_FLAGS);
			if (*sym == XKB_KEY_NoSymbol) {
				*sym = xkb_keysym_from_name(part, XKB_KEYSYM_CASE_INSENSITIVE);
			}
		}
	}
	return *sym != XKB_KEY_NoSymbol;
}

static void pointer_to(struct pc_server *server, double x, double y)
{
	pc_activity(server);
	wlr_cursor_warp_closest(server->cursor, NULL, x, y);
	pc_cursor_motion(server, pc_now_ms());
}

static const char *snap_name(enum pc_snap s)
{
	return s == PC_SNAP_LEFT ? "left" : s == PC_SNAP_RIGHT ? "right" : "none";
}

static void run_command(struct pc_server *server, int fd, char *line)
{
	char *argv[8] = { 0 };
	int argc = 0;
	char *save = NULL;
	for (char *t = strtok_r(line, " \t\r\n", &save); t && argc < 8;
			t = strtok_r(NULL, " \t\r\n", &save)) {
		argv[argc++] = t;
	}
	if (argc == 0) {
		reply(fd, "error: empty command\n");
		return;
	}
	const char *cmd = argv[0];
	if (!strcmp(cmd, "ping")) {
		reply(fd, "pong\n");
	} else if (!strcmp(cmd, "windows")) {
		struct pc_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (!v->mapped) {
				continue;
			}
			reply(fd, "title=%s\tapp_id=%s\tx=%d\ty=%d\tw=%d\th=%d\tfocused=%d\t"
				"maximized=%d\tminimized=%d\tfullscreen=%d\tsnap=%s\tssd=%d\tx11=%d\n",
				pc_view_title(v), pc_view_app_id(v), v->x, v->y, v->w, v->h,
				server->focused == v, v->maximized, v->minimized, v->fullscreen,
				snap_name(v->snap), v->ssd, v->type == PC_VIEW_X11);
		}
	} else if (!strcmp(cmd, "outputs")) {
		struct pc_output *o;
		wl_list_for_each(o, &server->outputs, link) {
			reply(fd, "name=%s\tx=%d\ty=%d\tw=%d\th=%d\tscale=%.2f\tusable=%d,%d,%d,%d"
				"\tenabled=%d\tpower=%d\tmode=%dx%d\ttransform=%d\n",
				o->wlr_output->name, o->full.x, o->full.y, o->full.width,
				o->full.height, o->wlr_output->scale, o->usable.x, o->usable.y,
				o->usable.width, o->usable.height, o->in_layout,
				o->in_layout && !o->dpms_off && o->wlr_output->enabled,
				o->wlr_output->width, o->wlr_output->height, o->wlr_output->transform);
		}
	} else if ((!strcmp(cmd, "key") || !strcmp(cmd, "keyhold")) && argc == 2) {
		uint32_t mods;
		xkb_keysym_t sym;
		if (!parse_combo(argv[1], &mods, &sym)) {
			reply(fd, "error: unknown key '%s'\n", argv[1]);
			return;
		}
		pc_activity(server);
		bool handled = pc_handle_shortcut(server, mods, sym);
		if (!strcmp(cmd, "key")) {
			pc_modifiers_released(server, 0);
		}
		reply(fd, "%s\n", handled ? "handled" : "not-handled");
	} else if (!strcmp(cmd, "keyrelease")) {
		pc_modifiers_released(server, 0);
	} else if (!strcmp(cmd, "pointer") && argc == 3) {
		pointer_to(server, atof(argv[1]), atof(argv[2]));
	} else if (!strcmp(cmd, "button") && argc == 2) {
		pc_cursor_button(server, pc_now_ms(), BTN_LEFT, !strcmp(argv[1], "press"));
	} else if ((!strcmp(cmd, "click") || !strcmp(cmd, "dblclick")) && argc == 3) {
		pointer_to(server, atof(argv[1]), atof(argv[2]));
		int times = !strcmp(cmd, "dblclick") ? 2 : 1;
		for (int i = 0; i < times; i++) {
			pc_cursor_button(server, pc_now_ms(), BTN_LEFT, true);
			pc_cursor_button(server, pc_now_ms(), BTN_LEFT, false);
		}
	} else if (!strcmp(cmd, "drag") && argc == 5) {
		double x1 = atof(argv[1]), y1 = atof(argv[2]);
		double x2 = atof(argv[3]), y2 = atof(argv[4]);
		pointer_to(server, x1, y1);
		pc_cursor_button(server, pc_now_ms(), BTN_LEFT, true);
		for (int i = 1; i <= 10; i++) {
			pointer_to(server, x1 + (x2 - x1) * i / 10, y1 + (y2 - y1) * i / 10);
		}
		pc_cursor_button(server, pc_now_ms(), BTN_LEFT, false);
	} else if (!strcmp(cmd, "cursor")) {
		reply(fd, "x=%d\ty=%d\n", (int)server->cursor->x, (int)server->cursor->y);
	} else if (!strcmp(cmd, "lock")) {
		pc_lock_now(server, "control socket");
	} else if (!strcmp(cmd, "lockstate")) {
		reply(fd, "%s\n", pc_lock_state(server));
	} else if (!strcmp(cmd, "output") && argc >= 3) {
		char err[160] = "";
		if (!pc_display_configure(server, argv[1], argv[2], argc >= 4 ? argv[3] : NULL,
				err, sizeof(err))) {
			reply(fd, "error: %s\n", err);
			return;
		}
	} else if (!strcmp(cmd, "nightlight")) {
		int h, m;
		if (argc == 2 && sscanf(argv[1], "%d:%d", &h, &m) == 2) {
			reply(fd, "temperature=%d\n",
				pc_night_light_temp_at(&server->config, h * 60 + m));
		} else {
			reply(fd, "temperature=%d\tmode=%d\n", server->night_temp,
				server->config.night_light);
		}
	} else if (!strcmp(cmd, "quit")) {
		wl_display_terminate(server->display);
	} else {
		reply(fd, "error: unknown command '%s'\n", cmd);
		return;
	}
	reply(fd, "ok\n");
}

static void conn_close(struct conn *c)
{
	wl_event_source_remove(c->source);
	close(c->fd);
	free(c);
}

static int conn_readable(int fd, uint32_t mask, void *data)
{
	struct conn *c = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		conn_close(c);
		return 0;
	}
	ssize_t n = read(fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
	if (n <= 0) {
		if (n < 0 && errno == EAGAIN) {
			return 0;
		}
		conn_close(c);
		return 0;
	}
	c->len += n;
	c->buf[c->len] = '\0';
	char *nl = strchr(c->buf, '\n');
	if (!nl && c->len < sizeof(c->buf) - 1) {
		return 0;
	}
	if (nl) {
		*nl = '\0';
	}
	/* answer in blocking mode so a long reply is not cut short */
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	run_command(c->server, fd, c->buf);
	conn_close(c);
	return 0;
}

static int accept_conn(int fd, uint32_t mask, void *data)
{
	struct pc_server *server = data;
	int cfd = accept(fd, NULL, NULL);
	if (cfd < 0) {
		return 0;
	}
	fcntl(cfd, F_SETFD, FD_CLOEXEC);
	fcntl(cfd, F_SETFL, O_NONBLOCK);
	struct conn *c = calloc(1, sizeof(*c));
	c->server = server;
	c->fd = cfd;
	c->source = wl_event_loop_add_fd(server->loop, cfd, WL_EVENT_READABLE, conn_readable, c);
	return 0;
}

bool pc_control_init(struct pc_server *server, const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof(addr.sun_path)) {
		wlr_log(WLR_ERROR, "control socket path too long: %s", path);
		return false;
	}
	strcpy(addr.sun_path, path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		return false;
	}
	unlink(path);
	mode_t old = umask(0077);
	int r = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
	umask(old);
	if (r < 0 || listen(fd, 8) < 0) {
		wlr_log_errno(WLR_ERROR, "control socket %s", path);
		close(fd);
		return false;
	}
	server->control_fd = fd;
	server->control_path = strdup(path);
	server->control_source = wl_event_loop_add_fd(server->loop, fd, WL_EVENT_READABLE,
		accept_conn, server);
	wlr_log(WLR_INFO, "control socket: %s", path);
	return true;
}

void pc_control_finish(struct pc_server *server)
{
	if (server->control_source) {
		wl_event_source_remove(server->control_source);
		close(server->control_fd);
		unlink(server->control_path);
		free(server->control_path);
		server->control_source = NULL;
	}
}

/* portals-compositor msg COMMAND... */
int pc_control_client(const char *path, int argc, char **argv)
{
	if (!path || !*path) {
		fprintf(stderr, "portals-compositor msg: set PORTALS_COMPOSITOR_CONTROL\n");
		return 2;
	}
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("portals-compositor msg");
		return 2;
	}
	char line[512] = "";
	for (int i = 0; i < argc; i++) {
		strncat(line, argv[i], sizeof(line) - strlen(line) - 2);
		strncat(line, i + 1 < argc ? " " : "\n", sizeof(line) - strlen(line) - 1);
	}
	if (write(fd, line, strlen(line)) < 0) {
		perror("portals-compositor msg");
		return 2;
	}
	char buf[4096];
	ssize_t n;
	bool ok = false;
	char last[64] = "";
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		fwrite(buf, 1, n, stdout);
		size_t keep = n < (ssize_t)sizeof(last) - 1 ? (size_t)n : sizeof(last) - 1;
		memcpy(last, buf + n - keep, keep);
		last[keep] = '\0';
	}
	size_t ll = strlen(last);
	ok = ll >= 3 && !strcmp(last + ll - 3, "ok\n");
	close(fd);
	return ok ? 0 : 1;
}
